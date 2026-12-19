// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * mercury_editor_ffi.h
 *
 * C ABI bridge exposing Mercury's toolkit-independent EditorScene, UIBuilder,
 * InputActionsWindow, AnimatorWindow, VcsManager, Profiler, offscreen
 * rendering, and OverlayCanvas gizmo command stream to the Rust GPUI editor
 * (`editor_gpui/`).
 */
#ifndef MERCURY_EDITOR_FFI_H
#define MERCURY_EDITOR_FFI_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define MERCURY_FFI_EXPORT __declspec(dllexport)
#else
#define MERCURY_FFI_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MercuryEditorContext MercuryEditorContext;

// 2D vector overlay primitive emitted by SceneView / UIBuilder RenderOverlays()
// for GPU-accelerated painting inside GPUI's canvas() element.
typedef enum MeOverlayKind {
  ME_OVERLAY_LINE = 0,
  ME_OVERLAY_CIRCLE = 1,
  ME_OVERLAY_CIRCLE_FILLED = 2,
  ME_OVERLAY_RECT = 3,
  ME_OVERLAY_RECT_FILLED = 4,
  ME_OVERLAY_QUAD = 5,
  ME_OVERLAY_QUAD_FILLED = 6,
  ME_OVERLAY_TRIANGLE_FILLED = 7,
  ME_OVERLAY_TEXT = 8,
} MeOverlayKind;

typedef struct MeOverlayCmd {
  uint32_t kind;         // MeOverlayKind
  uint32_t rgba;         // R | (G << 8) | (B << 16) | (A << 24)
  float p[8];            // Coordinates / radii depending on kind
  float thickness;       // Stroke width in logical px
  float rounding;        // Corner radius in logical px
  uint32_t text_offset;  // Byte offset into UTF-8 text buffer (ME_OVERLAY_TEXT)
  uint32_t text_len;     // Byte length into UTF-8 text buffer
} MeOverlayCmd;

// Zero-allocation POD tick snapshot polled on every frame tick instead of
// serializing JSON or touching the filesystem.
typedef struct MeFastTickState {
  uint64_t hierarchy_revision;
  uint64_t map_revision;
  uint64_t selection_revision;
  uint64_t view_revision;
  uint64_t console_version;
  uint64_t selected_uid;
  uint64_t ui_builder_rev;
  uint64_t input_actions_rev;
  uint64_t animator_rev;
  uint64_t vcs_rev;
  uint64_t activity_rev;
  uint64_t agent_edit_count;
  uint64_t consent_rev;
  uint64_t scene_frame_id;
  uint64_t preview_frame_id;
  uint64_t ui_frame_id;
  uint64_t asset_preview_rev;
  float fps;
  int32_t tool;          // 0=move, 1=rotate, 2=scale
  int32_t handle_space;  // 0=local, 1=global
  int32_t play_state;    // 0=idle, 1=building, 2=schema, 3=running
  uint32_t flags;        // ME_TICK_FLAG_* bitmask
} MeFastTickState;

#define ME_TICK_FLAG_HAS_PROJECT (1u << 0)
#define ME_TICK_FLAG_DIRTY (1u << 1)
#define ME_TICK_FLAG_HAS_UNSAVED (1u << 2)
#define ME_TICK_FLAG_CAN_UNDO (1u << 3)
#define ME_TICK_FLAG_CAN_REDO (1u << 4)
#define ME_TICK_FLAG_IS_PLAYING (1u << 5)
#define ME_TICK_FLAG_VIEW_2D (1u << 6)
#define ME_TICK_FLAG_RELEASE_BUSY (1u << 7)
#define ME_TICK_FLAG_MODEL_PRELOADING (1u << 8)
#define ME_TICK_FLAG_FOCUS_UI (1u << 9)
#define ME_TICK_FLAG_FOCUS_INPUT (1u << 10)
#define ME_TICK_FLAG_FOCUS_ANIM (1u << 11)
#define ME_TICK_FLAG_SHOW_METAL_HUD (1u << 12)
#define ME_TICK_FLAG_RENDER_ACTIVE (1u << 13)
#define ME_TICK_FLAG_GPU_BUSY (1u << 14)

// --- Lifecycle & Main Loop --------------------------------------------------

MERCURY_FFI_EXPORT MercuryEditorContext* me_create(const char* initial_project,
                                                   const char* initial_map);
MERCURY_FFI_EXPORT void me_destroy(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_step_frame(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_poll_tick_state(MercuryEditorContext* ctx,
                                          MeFastTickState* out);
MERCURY_FFI_EXPORT void me_free_string(char* str);
MERCURY_FFI_EXPORT void me_set_modal_dialog(MercuryEditorContext* ctx,
                                            const char* title);

// macOS helper: GPUI 0.2.2 omits `rightMouseDragged:` / `otherMouseDragged:`
// selectors on `GPUIView` even though its event parser handles them.
MERCURY_FFI_EXPORT void me_install_macos_gpui_drag_fix(void);
MERCURY_FFI_EXPORT void me_set_cursor_locked(int locked);
MERCURY_FFI_EXPORT int me_consume_cursor_delta(float* out_dx, float* out_dy);

// macOS helper: detaches the visible "Window" menu from NSApp.windowsMenu
// (so macOS does not inject Move & Resize / Full Screen Tile / Move to
// <Display> / window list items), strips any system-injected items, and updates
// native checkmarks for items whose titles appear in `checked_titles_pipe`
// (pipe `|` separated).
MERCURY_FFI_EXPORT void me_macos_sync_window_menu(
    const char* checked_titles_pipe);

// macOS helper: shows the standard native About panel for Mercury Editor.
MERCURY_FFI_EXPORT void me_macos_show_about_panel(void);

// --- State Snapshot & Project Actions ---------------------------------------

MERCURY_FFI_EXPORT int me_has_project(const MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_get_state_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_open_project(MercuryEditorContext* ctx,
                                       const char* path);
MERCURY_FFI_EXPORT char* me_create_project_json(MercuryEditorContext* ctx,
                                                const char* parent_folder,
                                                const char* name, int is_3d);
MERCURY_FFI_EXPORT void me_remove_recent_project(MercuryEditorContext* ctx,
                                                 const char* path);
MERCURY_FFI_EXPORT void me_close_project(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_save_map(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_save_all_dirty(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_discard_all_changes(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_save_map_as(MercuryEditorContext* ctx,
                                      const char* res_path);
MERCURY_FFI_EXPORT void me_new_map(MercuryEditorContext* ctx,
                                   const char* res_path);
MERCURY_FFI_EXPORT int me_set_main_map(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_open_map_res(MercuryEditorContext* ctx,
                                       const char* res_path);
MERCURY_FFI_EXPORT void me_undo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_redo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_toggle_play(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_build_scripts(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_build_game(MercuryEditorContext* ctx,
                                     const char* output_dir);
MERCURY_FFI_EXPORT int me_open_project_in_ide(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_open_in_external_editor(MercuryEditorContext* ctx,
                                                   const char* rel_or_abs_path);
MERCURY_FFI_EXPORT void me_import_model(MercuryEditorContext* ctx,
                                        const char* res_path);
MERCURY_FFI_EXPORT void me_frame_selected(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_frame_map(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_set_tool(MercuryEditorContext* ctx, int tool);
MERCURY_FFI_EXPORT void me_toggle_handle_space(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_toggle_view_2d(MercuryEditorContext* ctx);

// Open sub-editors for project assets (sets focus request flags in state JSON).
MERCURY_FFI_EXPORT void me_open_in_ui_builder(MercuryEditorContext* ctx,
                                              const char* res_path);
MERCURY_FFI_EXPORT void me_open_in_input_actions(MercuryEditorContext* ctx,
                                                 const char* res_path);
MERCURY_FFI_EXPORT void me_open_in_animator(MercuryEditorContext* ctx,
                                            const char* res_path);

// Project file creation & management.
MERCURY_FFI_EXPORT int me_create_folder(MercuryEditorContext* ctx,
                                        const char* rel_dir, const char* name);
MERCURY_FFI_EXPORT void me_create_asset(MercuryEditorContext* ctx,
                                        const char* rel_dir,
                                        const char* asset_type);
MERCURY_FFI_EXPORT void me_create_ui_file(MercuryEditorContext* ctx,
                                          const char* rel_dir,
                                          const char* kind);
MERCURY_FFI_EXPORT void me_create_input_actions_file(MercuryEditorContext* ctx,
                                                     const char* rel_dir);
MERCURY_FFI_EXPORT void me_create_animator_file(MercuryEditorContext* ctx,
                                                const char* rel_dir);
MERCURY_FFI_EXPORT int me_create_script(MercuryEditorContext* ctx, int kind,
                                        const char* class_name);
MERCURY_FFI_EXPORT int me_delete_project_path(MercuryEditorContext* ctx,
                                              const char* rel_path);
MERCURY_FFI_EXPORT char* me_list_project_files_json(MercuryEditorContext* ctx,
                                                    const char* asset_type);

// --- Hierarchy & Scene Editing ----------------------------------------------

MERCURY_FFI_EXPORT char* me_get_hierarchy_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_select_uid(MercuryEditorContext* ctx, uint64_t uid);
MERCURY_FFI_EXPORT void me_select_asset(MercuryEditorContext* ctx,
                                        const char* res_path);
MERCURY_FFI_EXPORT uint64_t me_create_preset(MercuryEditorContext* ctx,
                                             int preset_id);
MERCURY_FFI_EXPORT int me_reparent_node(MercuryEditorContext* ctx, uint64_t uid,
                                        uint64_t new_parent_uid, int index);
MERCURY_FFI_EXPORT void me_delete_selected(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_duplicate_selected(MercuryEditorContext* ctx);

// --- Inspector (Node + Asset) -----------------------------------------------

MERCURY_FFI_EXPORT char* me_get_inspector_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_get_asset_inspector_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT size_t me_asset_preview_copy_pixels(
    MercuryEditorContext* ctx, const char* res_path, int max_width,
    int max_height, float yaw_deg, float pitch_deg, float zoom, int swap_rb,
    int* out_w, int* out_h, uint8_t* dst, size_t dst_cap);
MERCURY_FFI_EXPORT int me_set_asset_prop(MercuryEditorContext* ctx,
                                         const char* prop_name,
                                         const char* kind,
                                         const char* value_json);
MERCURY_FFI_EXPORT char* me_get_available_components_json(
    MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_set_selected_name(MercuryEditorContext* ctx,
                                             const char* name);
MERCURY_FFI_EXPORT void me_set_selected_tag(MercuryEditorContext* ctx,
                                            const char* tag);
MERCURY_FFI_EXPORT void me_set_selected_layer(MercuryEditorContext* ctx,
                                              int layer);
MERCURY_FFI_EXPORT void me_set_selected_active(MercuryEditorContext* ctx,
                                               int active);
MERCURY_FFI_EXPORT void me_set_selected_transform(MercuryEditorContext* ctx,
                                                  const float pos[3],
                                                  const float rot[3],
                                                  const float scale[3],
                                                  int coalesced);
MERCURY_FFI_EXPORT void me_commit_edit(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_set_component_bool(MercuryEditorContext* ctx,
                                              size_t comp_index,
                                              const char* prop_name, int val);
MERCURY_FFI_EXPORT void me_set_component_float(MercuryEditorContext* ctx,
                                               size_t comp_index,
                                               const char* prop_name,
                                               double val, int coalesced);
MERCURY_FFI_EXPORT void me_set_component_int(MercuryEditorContext* ctx,
                                             size_t comp_index,
                                             const char* prop_name, int64_t val,
                                             int coalesced);
MERCURY_FFI_EXPORT void me_set_component_string(MercuryEditorContext* ctx,
                                                size_t comp_index,
                                                const char* prop_name,
                                                const char* val);
MERCURY_FFI_EXPORT void me_set_component_vec2(MercuryEditorContext* ctx,
                                              size_t comp_index,
                                              const char* prop_name,
                                              const float v[2], int coalesced);
MERCURY_FFI_EXPORT void me_set_component_vec3(MercuryEditorContext* ctx,
                                              size_t comp_index,
                                              const char* prop_name,
                                              const float v[3], int coalesced);
MERCURY_FFI_EXPORT void me_set_component_color(MercuryEditorContext* ctx,
                                               size_t comp_index,
                                               const char* prop_name,
                                               const float rgba[4],
                                               int coalesced);
MERCURY_FFI_EXPORT void me_set_component_resource(MercuryEditorContext* ctx,
                                                  size_t comp_index,
                                                  const char* prop_name,
                                                  const char* res_path);
MERCURY_FFI_EXPORT void me_set_component_node_path(MercuryEditorContext* ctx,
                                                   size_t comp_index,
                                                   const char* prop_name,
                                                   const char* node_path);
MERCURY_FFI_EXPORT int me_add_component(MercuryEditorContext* ctx,
                                        const char* comp_type);
MERCURY_FFI_EXPORT int me_remove_component(MercuryEditorContext* ctx,
                                           size_t comp_index);
MERCURY_FFI_EXPORT int me_move_component(MercuryEditorContext* ctx,
                                         size_t from_index, size_t to_index);
MERCURY_FFI_EXPORT int me_reset_component(MercuryEditorContext* ctx,
                                          size_t comp_index);
MERCURY_FFI_EXPORT int me_reset_component_prop(MercuryEditorContext* ctx,
                                               size_t comp_index,
                                               const char* prop_name);
MERCURY_FFI_EXPORT int me_set_component_raw_value(MercuryEditorContext* ctx,
                                                  size_t comp_index,
                                                  const char* prop_name,
                                                  const char* raw_text);
MERCURY_FFI_EXPORT void me_preview_audio_clip(MercuryEditorContext* ctx,
                                              const char* res_path);
MERCURY_FFI_EXPORT void me_stop_audio_preview(MercuryEditorContext* ctx);

// --- Console & Project Browser ----------------------------------------------

MERCURY_FFI_EXPORT char* me_get_console_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_console_clear(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_console_open_script_location(
    MercuryEditorContext* ctx, const char* line_text);
MERCURY_FFI_EXPORT char* me_list_project_dir_json(MercuryEditorContext* ctx,
                                                  const char* rel_dir);
MERCURY_FFI_EXPORT char* me_search_project_files_json(MercuryEditorContext* ctx,
                                                      const char* query);
MERCURY_FFI_EXPORT void me_reveal_in_os(MercuryEditorContext* ctx,
                                        const char* rel_path);

// --- Scene Viewport, Camera Preview & GPU Overlays --------------------------

MERCURY_FFI_EXPORT void me_viewport_set_size(MercuryEditorContext* ctx,
                                             int width, int height);
MERCURY_FFI_EXPORT size_t me_viewport_copy_pixels(MercuryEditorContext* ctx,
                                                  int swap_rb, int* out_w,
                                                  int* out_h,
                                                  uint64_t* out_frame_id,
                                                  uint8_t* dst, size_t dst_cap);
MERCURY_FFI_EXPORT size_t me_viewport_copy_pixels_direct(
    MercuryEditorContext* ctx, uint64_t last_frame_id, int swap_rb, int* out_w,
    int* out_h, uint64_t* out_frame_id, uint8_t* dst, size_t dst_cap);
// macOS zero-copy viewport surface: returns a CFRetain'd CVPixelBufferRef
// (4:2:0 full-range NV12) for GPUI Window::paint_surface, or NULL if no newer
// frame is ready or zero-copy surfaces are unavailable.
MERCURY_FFI_EXPORT void* me_viewport_acquire_macos_surface(
    MercuryEditorContext* ctx, uint64_t last_frame_id, int* out_w, int* out_h,
    uint64_t* out_frame_id);
MERCURY_FFI_EXPORT size_t me_preview_copy_pixels(
    MercuryEditorContext* ctx, int req_w, int req_h, int swap_rb, int* out_w,
    int* out_h, uint64_t* out_frame_id, char* label_buf, size_t label_cap,
    uint8_t* dst, size_t dst_cap);
MERCURY_FFI_EXPORT size_t me_preview_copy_pixels_direct(
    MercuryEditorContext* ctx, int req_w, int req_h, uint64_t last_frame_id,
    int swap_rb, int* out_w, int* out_h, uint64_t* out_frame_id,
    char* label_buf, size_t label_cap, uint8_t* dst, size_t dst_cap);
MERCURY_FFI_EXPORT size_t me_ui_copy_pixels_direct(
    MercuryEditorContext* ctx, uint64_t last_frame_id, int swap_rb, int* out_w,
    int* out_h, uint64_t* out_frame_id, uint8_t* dst, size_t dst_cap);

MERCURY_FFI_EXPORT void me_viewport_mouse_down(MercuryEditorContext* ctx,
                                               float x, float y, int button,
                                               int alt_down);
MERCURY_FFI_EXPORT void me_viewport_mouse_drag(MercuryEditorContext* ctx,
                                               float x, float y, int ctrl_snap);
MERCURY_FFI_EXPORT void me_viewport_mouse_up(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_viewport_mouse_hover(MercuryEditorContext* ctx,
                                                float x, float y, int hovered,
                                                int alt_down, int right_down);
MERCURY_FFI_EXPORT void me_viewport_wheel(MercuryEditorContext* ctx,
                                          float wheel_steps, float x, float y);
MERCURY_FFI_EXPORT void me_viewport_navigate(MercuryEditorContext* ctx,
                                             float dx, float dy, int left_down,
                                             int right_down, int middle_down,
                                             int wasdqe_mask, int shift_down,
                                             float dt);
MERCURY_FFI_EXPORT size_t me_viewport_build_overlays(
    MercuryEditorContext* ctx, float mouse_x, float mouse_y, int hovered,
    int alt_down, int right_down, const MeOverlayCmd** out_cmds,
    const char** out_text_buf, size_t* out_text_len);

// --- UI Builder (.uxml / .uss) ----------------------------------------------

MERCURY_FFI_EXPORT char* me_ui_get_state_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_ui_open(MercuryEditorContext* ctx,
                                  const char* res_path);
MERCURY_FFI_EXPORT void me_ui_close(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_ui_save(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_ui_revert(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_undo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_redo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_duplicate(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_delete(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_set_preview_mode(MercuryEditorContext* ctx,
                                               int enabled);
MERCURY_FFI_EXPORT void me_ui_set_canvas_size(MercuryEditorContext* ctx, int w,
                                              int h, int fit);
MERCURY_FFI_EXPORT void me_ui_fit(MercuryEditorContext* ctx, float vw,
                                  float vh);
MERCURY_FFI_EXPORT void me_ui_reset_zoom(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_set_theme(MercuryEditorContext* ctx,
                                        const char* theme_res_path);
MERCURY_FFI_EXPORT void me_ui_select_document(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_select_element(MercuryEditorContext* ctx,
                                             const char* path_csv);
MERCURY_FFI_EXPORT void me_ui_select_selector(MercuryEditorContext* ctx,
                                              int sheet_idx, int rule_idx);
MERCURY_FFI_EXPORT void me_ui_add_element(MercuryEditorContext* ctx,
                                          const char* type_name,
                                          const char* parent_path_csv);
MERCURY_FFI_EXPORT void me_ui_wrap_element(MercuryEditorContext* ctx,
                                           const char* path_csv);
MERCURY_FFI_EXPORT void me_ui_unwrap_element(MercuryEditorContext* ctx,
                                             const char* path_csv);
MERCURY_FFI_EXPORT void me_ui_set_attribute(MercuryEditorContext* ctx,
                                            const char* name,
                                            const char* value);
MERCURY_FFI_EXPORT void me_ui_set_classes(MercuryEditorContext* ctx,
                                          const char* classes_ws);
MERCURY_FFI_EXPORT void me_ui_set_style(MercuryEditorContext* ctx,
                                        const char* property,
                                        const char* value);
MERCURY_FFI_EXPORT void me_ui_unset_style(MercuryEditorContext* ctx,
                                          const char* property);
MERCURY_FFI_EXPORT int me_ui_add_sheet(MercuryEditorContext* ctx,
                                       const char* src);
MERCURY_FFI_EXPORT int me_ui_create_sheet(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_remove_sheet(MercuryEditorContext* ctx,
                                           int sheet_idx);
MERCURY_FFI_EXPORT int me_ui_add_rule(MercuryEditorContext* ctx,
                                      const char* selector_text);
MERCURY_FFI_EXPORT void me_ui_delete_rule(MercuryEditorContext* ctx,
                                          int sheet_idx, int rule_idx);
MERCURY_FFI_EXPORT void me_ui_update_preview(MercuryEditorContext* ctx,
                                             float dt);
MERCURY_FFI_EXPORT size_t me_ui_copy_pixels(MercuryEditorContext* ctx,
                                            int swap_rb, int* out_w, int* out_h,
                                            uint64_t* out_frame_id,
                                            uint8_t* dst, size_t dst_cap);
MERCURY_FFI_EXPORT size_t me_ui_build_overlays(MercuryEditorContext* ctx,
                                               float vw, float vh,
                                               const MeOverlayCmd** out_cmds,
                                               const char** out_text_buf,
                                               size_t* out_text_len);
MERCURY_FFI_EXPORT void me_ui_canvas_mouse_down(MercuryEditorContext* ctx,
                                                float lx, float ly, float vw,
                                                float vh, int button,
                                                int alt_down);
MERCURY_FFI_EXPORT void me_ui_canvas_mouse_drag(MercuryEditorContext* ctx,
                                                float lx, float ly, float dx,
                                                float dy);
MERCURY_FFI_EXPORT void me_ui_canvas_mouse_up(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_ui_canvas_mouse_move(MercuryEditorContext* ctx,
                                               float lx, float ly, float vw,
                                               float vh);
MERCURY_FFI_EXPORT void me_ui_canvas_wheel(MercuryEditorContext* ctx,
                                           float delta, int ctrl_down);

// UI Builder UX additions
MERCURY_FFI_EXPORT void me_ui_canvas_wheel_ex(MercuryEditorContext* ctx,
                                              float delta_y, float delta_x,
                                              float lx, float ly, float vw,
                                              float vh, int ctrl_down);
MERCURY_FFI_EXPORT void me_ui_canvas_zoom_by(MercuryEditorContext* ctx,
                                             float factor, float lx, float ly,
                                             float vw, float vh);
MERCURY_FFI_EXPORT void me_ui_canvas_double_click(MercuryEditorContext* ctx,
                                                  float lx, float ly, float vw,
                                                  float vh);
MERCURY_FFI_EXPORT void me_ui_canvas_layout(MercuryEditorContext* ctx, float vw,
                                            float vh, float* out_ox,
                                            float* out_oy, float* out_draw_w,
                                            float* out_draw_h, float* out_zoom,
                                            float* out_pan_x, float* out_pan_y);
MERCURY_FFI_EXPORT void me_ui_set_background(MercuryEditorContext* ctx, float r,
                                             float g, float b, float a);
MERCURY_FFI_EXPORT void me_ui_move_element(MercuryEditorContext* ctx,
                                           const char* from_csv,
                                           const char* parent_csv, int index);
MERCURY_FFI_EXPORT void me_ui_move_sibling(MercuryEditorContext* ctx,
                                           const char* path_csv, int delta);
MERCURY_FFI_EXPORT void me_ui_select_parent(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_ui_set_hovered_element(MercuryEditorContext* ctx,
                                                  const char* path_csv);
MERCURY_FFI_EXPORT void me_ui_duplicate_rule(MercuryEditorContext* ctx,
                                             int sheet_idx, int rule_idx);
MERCURY_FFI_EXPORT int me_ui_rename_rule(MercuryEditorContext* ctx,
                                         int sheet_idx, int rule_idx,
                                         const char* selector_text);
MERCURY_FFI_EXPORT char* me_ui_add_rule_checked(MercuryEditorContext* ctx,
                                                const char* selector_text);
MERCURY_FFI_EXPORT void me_ui_extract_to_class(MercuryEditorContext* ctx,
                                               const char* class_name);
MERCURY_FFI_EXPORT void me_ui_preview_pointer(MercuryEditorContext* ctx,
                                              float lx, float ly, float vw,
                                              float vh, int button, int action,
                                              float wheel_y, float wheel_x);
MERCURY_FFI_EXPORT void me_ui_preview_key(MercuryEditorContext* ctx,
                                          int key_code, int down, int mods,
                                          uint32_t character);
// End UI Builder UX additions

// --- Input Actions (.minput) ------------------------------------------------

MERCURY_FFI_EXPORT char* me_input_get_state_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_input_open(MercuryEditorContext* ctx,
                                     const char* res_path);
MERCURY_FFI_EXPORT void me_input_close(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_input_save(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_input_undo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_input_redo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_input_set_as_project(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_input_write_header(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_input_select_map(MercuryEditorContext* ctx,
                                            int index);
MERCURY_FFI_EXPORT int me_input_add_map(MercuryEditorContext* ctx,
                                        const char* name);
MERCURY_FFI_EXPORT void me_input_delete_map(MercuryEditorContext* ctx,
                                            const char* name);
MERCURY_FFI_EXPORT void me_input_select(MercuryEditorContext* ctx, int kind,
                                        int action_idx, int sub_idx);
MERCURY_FFI_EXPORT int me_input_add_action(MercuryEditorContext* ctx,
                                           const char* map_name);
MERCURY_FFI_EXPORT int me_input_add_binding(MercuryEditorContext* ctx,
                                            int action_idx);
MERCURY_FFI_EXPORT int me_input_add_composite(MercuryEditorContext* ctx,
                                              int action_idx);
MERCURY_FFI_EXPORT void me_input_delete_selected(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_input_duplicate_selected(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_input_set_action_name(MercuryEditorContext* ctx,
                                                 int action_idx,
                                                 const char* name);
MERCURY_FFI_EXPORT void me_input_set_action_type(MercuryEditorContext* ctx,
                                                 int action_idx, int type_id);
MERCURY_FFI_EXPORT void me_input_set_action_vector2(MercuryEditorContext* ctx,
                                                    int action_idx,
                                                    int vector2);
MERCURY_FFI_EXPORT void me_input_set_binding_path(MercuryEditorContext* ctx,
                                                  int action_idx,
                                                  int binding_idx,
                                                  const char* path);
MERCURY_FFI_EXPORT void me_input_set_composite_part_path(
    MercuryEditorContext* ctx, int action_idx, int composite_idx, int part,
    int idx, const char* path);
MERCURY_FFI_EXPORT void me_input_add_composite_part_path(
    MercuryEditorContext* ctx, int action_idx, int composite_idx, int part);
MERCURY_FFI_EXPORT void me_input_remove_composite_part_path(
    MercuryEditorContext* ctx, int action_idx, int composite_idx, int part,
    int idx);
MERCURY_FFI_EXPORT void me_input_set_generate_header(MercuryEditorContext* ctx,
                                                     int enabled);
MERCURY_FFI_EXPORT void me_input_set_class_name(MercuryEditorContext* ctx,
                                                const char* class_name);
MERCURY_FFI_EXPORT void me_input_set_header_path(MercuryEditorContext* ctx,
                                                 const char* header_path);

// --- Animator Controller (.manim) -------------------------------------------

MERCURY_FFI_EXPORT char* me_anim_get_state_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_anim_open(MercuryEditorContext* ctx,
                                    const char* res_path);
MERCURY_FFI_EXPORT void me_anim_close(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_anim_save(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_undo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_redo(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_auto_layout(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_set_model(MercuryEditorContext* ctx,
                                          const char* model_res);
MERCURY_FFI_EXPORT void me_anim_set_loop_all(MercuryEditorContext* ctx,
                                             int loop_all);
MERCURY_FFI_EXPORT void me_anim_select_layer(MercuryEditorContext* ctx,
                                             int layer_idx);
MERCURY_FFI_EXPORT int me_anim_add_layer(MercuryEditorContext* ctx,
                                         const char* name);
MERCURY_FFI_EXPORT void me_anim_remove_layer(MercuryEditorContext* ctx,
                                             int layer_idx);
MERCURY_FFI_EXPORT void me_anim_set_layer_weight(MercuryEditorContext* ctx,
                                                 int layer_idx, float weight);
MERCURY_FFI_EXPORT void me_anim_set_layer_additive(MercuryEditorContext* ctx,
                                                   int layer_idx, int additive);
MERCURY_FFI_EXPORT int me_anim_add_param(MercuryEditorContext* ctx, int type_id,
                                         const char* name);
MERCURY_FFI_EXPORT void me_anim_remove_param(MercuryEditorContext* ctx,
                                             int param_idx);
MERCURY_FFI_EXPORT void me_anim_set_param_default(MercuryEditorContext* ctx,
                                                  int param_idx, float value);
MERCURY_FFI_EXPORT void me_anim_rename_param(MercuryEditorContext* ctx,
                                             int param_idx, const char* name);
MERCURY_FFI_EXPORT void me_anim_select(MercuryEditorContext* ctx, int kind,
                                       int index);
MERCURY_FFI_EXPORT int me_anim_add_state(MercuryEditorContext* ctx,
                                         const char* name, float x, float y);
MERCURY_FFI_EXPORT void me_anim_delete_selected(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_duplicate_selected(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_set_default_state(MercuryEditorContext* ctx,
                                                  int state_idx);
MERCURY_FFI_EXPORT void me_anim_set_state_pos(MercuryEditorContext* ctx,
                                              int state_idx, float x, float y,
                                              int coalesced);
MERCURY_FFI_EXPORT void me_anim_set_state_clip(MercuryEditorContext* ctx,
                                               int state_idx, const char* clip);
MERCURY_FFI_EXPORT void me_anim_set_state_speed(MercuryEditorContext* ctx,
                                                int state_idx, float speed);
MERCURY_FFI_EXPORT void me_anim_rename_state(MercuryEditorContext* ctx,
                                             int state_idx, const char* name);
MERCURY_FFI_EXPORT int me_anim_add_transition(MercuryEditorContext* ctx,
                                              int from_idx, int to_idx);
MERCURY_FFI_EXPORT void me_anim_set_transition_duration(
    MercuryEditorContext* ctx, int trans_idx, float duration);
MERCURY_FFI_EXPORT void me_anim_set_transition_exit_time(
    MercuryEditorContext* ctx, int trans_idx, int has_exit_time,
    float exit_time);
MERCURY_FFI_EXPORT int me_anim_add_condition(MercuryEditorContext* ctx,
                                             int trans_idx);
MERCURY_FFI_EXPORT void me_anim_remove_condition(MercuryEditorContext* ctx,
                                                 int trans_idx, int cond_idx);
MERCURY_FFI_EXPORT void me_anim_set_condition(MercuryEditorContext* ctx,
                                              int trans_idx, int cond_idx,
                                              const char* param, int mode_id,
                                              float threshold);
// Animator UX helpers
MERCURY_FFI_EXPORT void me_anim_begin_edit(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_commit_edit(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_anim_set_entry_pos(MercuryEditorContext* ctx,
                                              float x, float y, int coalesced);
MERCURY_FFI_EXPORT void me_anim_set_any_state_pos(MercuryEditorContext* ctx,
                                                  float x, float y,
                                                  int coalesced);
MERCURY_FFI_EXPORT void me_anim_move_param(MercuryEditorContext* ctx,
                                           int param_idx, int delta);
MERCURY_FFI_EXPORT void me_anim_set_param_type(MercuryEditorContext* ctx,
                                               int param_idx, int type_id);
MERCURY_FFI_EXPORT void me_anim_move_layer(MercuryEditorContext* ctx,
                                           int layer_idx, int delta);
MERCURY_FFI_EXPORT void me_anim_remove_state(MercuryEditorContext* ctx,
                                             int state_idx);
MERCURY_FFI_EXPORT int me_anim_duplicate_state(MercuryEditorContext* ctx,
                                               int state_idx);
MERCURY_FFI_EXPORT void me_anim_remove_transition(MercuryEditorContext* ctx,
                                                  int trans_idx);
MERCURY_FFI_EXPORT void me_anim_move_transition(MercuryEditorContext* ctx,
                                                int trans_idx, int delta);
MERCURY_FFI_EXPORT void me_anim_set_transition_fixed_duration(
    MercuryEditorContext* ctx, int trans_idx, int fixed);
MERCURY_FFI_EXPORT void me_anim_set_transition_offset(MercuryEditorContext* ctx,
                                                      int trans_idx,
                                                      float offset);

// --- Version Control (Git / Lore) -------------------------------------------

MERCURY_FFI_EXPORT char* me_vcs_get_state_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_trust(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_refresh(MercuryEditorContext* ctx,
                                       int include_network);
MERCURY_FFI_EXPORT void me_vcs_fetch(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_pull(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_sync(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_push(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_stage(MercuryEditorContext* ctx,
                                     const char* path);
MERCURY_FFI_EXPORT void me_vcs_stage_all(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_unstage(MercuryEditorContext* ctx,
                                       const char* path);
MERCURY_FFI_EXPORT void me_vcs_unstage_all(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_discard(MercuryEditorContext* ctx, int section,
                                       const char* path);
MERCURY_FFI_EXPORT void me_vcs_commit(MercuryEditorContext* ctx,
                                      const char* message, int amend,
                                      int then_push);
MERCURY_FFI_EXPORT void me_vcs_switch_branch(MercuryEditorContext* ctx,
                                             const char* name, int is_remote);
MERCURY_FFI_EXPORT void me_vcs_select_diff(MercuryEditorContext* ctx,
                                           int section, const char* path);

// --- Flamegraph Profiler ----------------------------------------------------

MERCURY_FFI_EXPORT char* me_prof_get_state_json(MercuryEditorContext* ctx,
                                                uint64_t selected_frame);
MERCURY_FFI_EXPORT void me_prof_set_recording(MercuryEditorContext* ctx,
                                              int enabled);
MERCURY_FFI_EXPORT void me_prof_clear(MercuryEditorContext* ctx);

// --- Preferences, Build & Package, GI, Trust, Migration, Updates, Crashes ---

MERCURY_FFI_EXPORT void me_set_metal_hud(MercuryEditorContext* ctx,
                                         int enabled);
MERCURY_FFI_EXPORT char* me_bake_scene_gi_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_get_preferences_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_save_preferences_json(MercuryEditorContext* ctx,
                                                  const char* prefs_json);
MERCURY_FFI_EXPORT char* me_get_build_config_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_build_game_config_json(MercuryEditorContext* ctx,
                                                   const char* config_json);
MERCURY_FFI_EXPORT char* me_get_about_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_get_updater_state_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_launch_update_check_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_launch_update_and_relaunch_json(
    MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_get_crash_reports_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_mark_crashes_read(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_clear_crash_reports(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_open_crash_folder(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_get_project_trust_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_set_project_trust_json(MercuryEditorContext* ctx,
                                                   int trusted);
MERCURY_FFI_EXPORT char* me_get_migration_plan_json(MercuryEditorContext* ctx,
                                                    int rewrite_cpp,
                                                    int create_backup);
MERCURY_FFI_EXPORT char* me_apply_migration_json(MercuryEditorContext* ctx,
                                                 int rewrite_cpp,
                                                 int create_backup);
MERCURY_FFI_EXPORT void me_dismiss_migration(MercuryEditorContext* ctx);

// --- Extended VCS & Animator Actions ----------------------------------------

MERCURY_FFI_EXPORT void me_vcs_set_backend(MercuryEditorContext* ctx,
                                           const char* backend_id);
MERCURY_FFI_EXPORT void me_vcs_init_git_json(MercuryEditorContext* ctx,
                                             const char* opts_json);
MERCURY_FFI_EXPORT void me_vcs_init_lore(MercuryEditorContext* ctx,
                                         const char* server_url,
                                         const char* repo_name);
MERCURY_FFI_EXPORT void me_vcs_cancel(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_clear_error(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_vcs_op_action(MercuryEditorContext* ctx,
                                         const char* action);
MERCURY_FFI_EXPORT void me_vcs_resolve_conflict(MercuryEditorContext* ctx,
                                                const char* path,
                                                const char* mode);
MERCURY_FFI_EXPORT void me_vcs_branch_action(MercuryEditorContext* ctx,
                                             const char* action,
                                             const char* name,
                                             const char* extra);
MERCURY_FFI_EXPORT void me_vcs_tag_action(MercuryEditorContext* ctx,
                                          const char* action, const char* name,
                                          const char* target);
MERCURY_FFI_EXPORT void me_vcs_stash_action(MercuryEditorContext* ctx,
                                            const char* action,
                                            const char* arg);
MERCURY_FFI_EXPORT void me_vcs_lfs_action(MercuryEditorContext* ctx,
                                          const char* action, const char* arg);
MERCURY_FFI_EXPORT void me_vcs_add_to_gitignore(MercuryEditorContext* ctx,
                                                const char* path);
MERCURY_FFI_EXPORT void me_vcs_show_revision(MercuryEditorContext* ctx,
                                             const char* rev_id);
MERCURY_FFI_EXPORT void me_vcs_set_all_branches(MercuryEditorContext* ctx,
                                                int show_all);
MERCURY_FFI_EXPORT void me_vcs_history_action(MercuryEditorContext* ctx,
                                              const char* action,
                                              const char* rev_id);
MERCURY_FFI_EXPORT void me_anim_set_root_motion_node(MercuryEditorContext* ctx,
                                                     const char* node_name);
MERCURY_FFI_EXPORT void me_anim_set_clip_looping(MercuryEditorContext* ctx,
                                                 const char* clip_name,
                                                 int loop_on);
MERCURY_FFI_EXPORT void me_anim_rename_layer(MercuryEditorContext* ctx,
                                             int layer_idx, const char* name);

// --- Agent Activity & Checkpoints -------------------------------------------

MERCURY_FFI_EXPORT char* me_get_activity_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT void me_clear_activity(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_revert_agent_session_json(MercuryEditorContext* ctx,
                                                      const char* client);
MERCURY_FFI_EXPORT char* me_list_checkpoints_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT char* me_create_checkpoint_json(MercuryEditorContext* ctx,
                                                   const char* label);
MERCURY_FFI_EXPORT char* me_restore_checkpoint_json(MercuryEditorContext* ctx,
                                                    const char* ref);

// --- Per-Client Consent & Edit Review (Phase B) -----------------------------

MERCURY_FFI_EXPORT char* me_get_consent_json(MercuryEditorContext* ctx);
MERCURY_FFI_EXPORT int me_resolve_client_approval(MercuryEditorContext* ctx,
                                                  const char* client,
                                                  const char* scope);
MERCURY_FFI_EXPORT int me_resolve_edit_review(MercuryEditorContext* ctx,
                                              uint64_t review_id, int accepted,
                                              const char* note);
MERCURY_FFI_EXPORT void me_remove_client_grant(MercuryEditorContext* ctx,
                                               const char* client);
MERCURY_FFI_EXPORT void me_set_review_edits(MercuryEditorContext* ctx,
                                            int enabled);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // MERCURY_EDITOR_FFI_H
