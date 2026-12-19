// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Comprehensive test suite for pure-Rust `.minput` (`InputActionsDoc`) and
//! `.manim` (`AnimatorDoc`) sub-editor backends.
//!
//! Includes 1:1 ports of:
//! - `tests/animator_window_test.cc`
//! - `tests/animator_controller_test.cc`
//! - `tests/input_actions_test.cc`
//! - `tests/rpc_tools_authoring_project_test.cc` (`manage_input_actions`)
//! - `tests/rpc_tools_m5_test.cc` (`inspect_or_edit_animator`)
//!
//! Also covers UI JSON snapshot parity and `InspectAsset` integration.

use std::fs;
use std::path::{Path, PathBuf};

use glam::Vec2;
use mercury_scene::animator::{
    AnimatorBlend, AnimatorConditionMode, AnimatorController, AnimatorDoc, AnimatorParameterType,
    AnimatorSelection, AnimatorSelectionKind, DEFAULT_ANY_STATE_POS, DEFAULT_ENTRY_POS,
    inspect_or_edit_animator_rpc,
};
use mercury_scene::input_actions::{
    Composite2D, DEFAULT_INPUT_HEADER_V2, InputActionDesc, InputActionType, InputActionsDesc,
    InputActionsDoc, InputProjectContext, InputSelection, InputSelectionKind,
    generate_input_actions_cpp, input_action_identifier, known_control_paths,
    manage_input_actions_rpc, parse_input_actions, save_input_actions, serialize_input_actions,
    to_snake_case, validate_control_path,
};
use serde_json::json;
use tempfile::TempDir;

fn repo_root() -> PathBuf {
    // CARGO_MANIFEST_DIR is `<repo>/editor_gpui/crates/mercury-scene`.
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(Path::parent)
        .and_then(Path::parent)
        .expect("workspace must live under repo root")
        .to_path_buf()
}

fn sample_actions() -> InputActionsDesc {
    InputActionsDesc {
        maps: vec!["Player".to_owned(), "UI".to_owned(), "Empty".to_owned()],
        class_name: "GameInput".to_owned(),
        header: "res://src/generated/game_input.h".to_owned(),
        actions: vec![
            InputActionDesc {
                map: "Player".to_owned(),
                name: "Jump".to_owned(),
                action_type: InputActionType::Button,
                vector2: false,
                bindings: vec![
                    "<Keyboard>/space".to_owned(),
                    "<Gamepad>/buttonSouth".to_owned(),
                ],
                composites: Vec::new(),
            },
            InputActionDesc {
                map: "Player".to_owned(),
                name: "Move".to_owned(),
                action_type: InputActionType::Value,
                vector2: true,
                bindings: vec!["<Gamepad>/leftStick".to_owned()],
                composites: vec![Composite2D {
                    up: vec!["<Keyboard>/w".to_owned(), "<Keyboard>/upArrow".to_owned()],
                    down: vec!["<Keyboard>/s".to_owned()],
                    left: vec!["<Keyboard>/a".to_owned()],
                    right: vec!["<Keyboard>/d".to_owned()],
                }],
            },
            InputActionDesc {
                map: "UI".to_owned(),
                name: "Submit".to_owned(),
                action_type: InputActionType::PassThrough,
                vector2: false,
                bindings: Vec::new(),
                composites: Vec::new(),
            },
        ],
    }
}

fn create_template_manim(dir: &Path, rel: &str) -> PathBuf {
    let path = dir.join(rel);
    AnimatorController::default_template()
        .save(&path)
        .expect("save template manim");
    path
}

// ============================================================================
// 1:1 Ports of tests/animator_window_test.cc
// ============================================================================

#[test]
fn animator_window_create_edit_save_round_trips_positions_and_validates_cleanly() {
    let tmp = TempDir::new().unwrap();
    let manim = create_template_manim(tmp.path(), "animations/hero.manim");

    let mut doc = AnimatorDoc::with_project_root(tmp.path());
    doc.open("res://animations/hero.manim").unwrap();
    assert_eq!(doc.controller().layers.len(), 1);
    assert_eq!(doc.controller().layers[0].states.len(), 1);

    let p_speed = doc.add_parameter(AnimatorParameterType::Float, "Speed");
    let p_jump = doc.add_parameter(AnimatorParameterType::Trigger, "Jump");
    assert_eq!(p_speed, 0);
    assert_eq!(p_jump, 1);

    let run_idx = doc.add_state(0, "Run", Vec2::new(540.0, 120.0), AnimatorBlend::OneD);
    assert_eq!(run_idx, 1);
    doc.set_state_parameter(0, run_idx, "Speed");
    let m0 = doc.add_blend_motion(0, run_idx, "Walk");
    let m1 = doc.add_blend_motion(0, run_idx, "Sprint");
    doc.set_blend_motion_threshold(0, run_idx, m0, 0.2, false);
    doc.set_blend_motion_threshold(0, run_idx, m1, 1.0, false);

    let tr_idx = doc.add_transition(0, 0, run_idx);
    assert_eq!(tr_idx, 0);
    let cond_idx = doc.add_condition(0, tr_idx);
    doc.set_condition_parameter(0, tr_idx, cond_idx, "Speed");
    doc.set_condition_mode(0, tr_idx, cond_idx, AnimatorConditionMode::Greater);
    doc.set_condition_threshold(0, tr_idx, cond_idx, 0.1, false);

    // Renaming parameter propagates into blend tree parameter and transition condition.
    assert!(doc.rename_parameter(p_speed, "MoveSpeed"));
    assert_eq!(
        doc.controller().layers[0].states[run_idx as usize].parameter,
        "MoveSpeed"
    );
    assert_eq!(
        doc.controller().layers[0].transitions[tr_idx as usize].conditions[0].parameter,
        "MoveSpeed"
    );

    doc.set_state_pos(0, 0, Vec2::new(310.0, 140.0), false);
    assert!(doc.is_dirty());
    doc.save().unwrap();
    assert!(!doc.is_dirty());

    // Reload and verify positions + zero unknown-key warnings.
    let (reloaded, warnings) = AnimatorController::load(&manim).unwrap();
    assert_eq!(reloaded.layers[0].states.len(), 2);
    let pos0 = reloaded.layers[0].states[0].editor_pos.unwrap();
    assert!((pos0.x - 310.0).abs() < 1e-4);
    assert!((pos0.y - 140.0).abs() < 1e-4);
    let pos1 = reloaded.layers[0].states[1].editor_pos.unwrap();
    assert!((pos1.x - 540.0).abs() < 1e-4);
    assert!((pos1.y - 120.0).abs() < 1e-4);
    for w in &warnings {
        assert!(!w.contains("unknown key"), "unexpected warning: {w}");
    }
}

#[test]
fn animator_window_removing_state_remaps_transition_indices_and_undo_restores() {
    let tmp = TempDir::new().unwrap();
    create_template_manim(tmp.path(), "animations/remap.manim");

    let mut doc = AnimatorDoc::with_project_root(tmp.path());
    doc.open("res://animations/remap.manim").unwrap();

    let b = doc.add_state(0, "B", Vec2::new(400.0, 100.0), AnimatorBlend::Clip);
    let c = doc.add_state(0, "C", Vec2::new(600.0, 100.0), AnimatorBlend::Clip);
    doc.set_default_state(0, c);
    doc.add_transition(0, 0, c); // Idle -> C (should remap to 0 -> 1)
    doc.add_transition(0, b, c); // B -> C (should be removed)
    doc.add_transition(0, -1, c); // Any State -> C (should remap to -1 -> 1)

    doc.remove_state(0, b);
    let layer = &doc.controller().layers[0];
    assert_eq!(layer.states.len(), 2);
    assert_eq!(layer.states[1].name, "C");
    assert_eq!(layer.default_state, 1);
    assert_eq!(layer.transitions.len(), 2);
    assert_eq!(layer.transitions[0].from, 0);
    assert_eq!(layer.transitions[0].to, 1);
    assert_eq!(layer.transitions[1].from, -1);
    assert_eq!(layer.transitions[1].to, 1);

    assert!(doc.can_undo());
    doc.undo();
    assert_eq!(doc.controller().layers[0].states.len(), 3);
    assert_eq!(doc.controller().layers[0].transitions.len(), 3);
    assert!(doc.can_redo());
    doc.redo();
    assert_eq!(doc.controller().layers[0].states.len(), 2);
}

#[test]
fn animator_window_drag_coalescing_and_entry_any_state_positions_undo_cleanly() {
    let tmp = TempDir::new().unwrap();
    create_template_manim(tmp.path(), "animations/drag.manim");

    let mut doc = AnimatorDoc::with_project_root(tmp.path());
    doc.open("res://animations/drag.manim").unwrap();

    let orig_entry = doc.entry_pos(0);
    let orig_any = doc.any_state_pos(0);

    // NaN / Infinity positions are rejected without dirtying the controller.
    doc.set_entry_pos(0, Vec2::new(f32::NAN, 10.0), false);
    doc.set_any_state_pos(0, Vec2::new(10.0, f32::INFINITY), false);
    assert!(!doc.is_dirty());

    // Multi-frame coalesced drag produces exactly ONE undo step.
    doc.begin_edit();
    doc.set_entry_pos(0, orig_entry + Vec2::new(10.0, 5.0), true);
    doc.set_entry_pos(0, orig_entry + Vec2::new(40.0, 20.0), true);
    doc.set_entry_pos(0, orig_entry + Vec2::new(100.0, 60.0), true);
    doc.commit_edit();
    assert!((doc.entry_pos(0).x - (orig_entry.x + 100.0)).abs() < 1e-4);
    assert!((doc.entry_pos(0).y - (orig_entry.y + 60.0)).abs() < 1e-4);

    doc.undo();
    assert!((doc.entry_pos(0).x - orig_entry.x).abs() < 1e-4);
    assert!((doc.entry_pos(0).y - orig_entry.y).abs() < 1e-4);
    assert!(!doc.can_undo());

    // Zero-delta edit does not push undo.
    doc.set_any_state_pos(0, Vec2::new(80.0, 260.0), false);
    assert!((doc.any_state_pos(0).x - 80.0).abs() < 1e-4);
    doc.begin_edit();
    doc.set_any_state_pos(0, Vec2::new(80.0, 260.0), true);
    doc.commit_edit();
    doc.undo();
    assert!((doc.any_state_pos(0).x - orig_any.x).abs() < 1e-4);

    // delete_selected protects Entry and Any State.
    doc.select(AnimatorSelection {
        kind: AnimatorSelectionKind::Entry,
        index: 0,
    });
    doc.delete_selected();
    doc.select(AnimatorSelection {
        kind: AnimatorSelectionKind::AnyState,
        index: 0,
    });
    doc.delete_selected();
    assert_eq!(doc.controller().layers[0].states.len(), 1);
}

#[test]
fn animator_window_reorder_params_layers_transitions_and_normalize_defaults() {
    let tmp = TempDir::new().unwrap();
    create_template_manim(tmp.path(), "animations/reorder.manim");

    let mut doc = AnimatorDoc::with_project_root(tmp.path());
    doc.open("res://animations/reorder.manim").unwrap();

    let p_f = doc.add_parameter(AnimatorParameterType::Float, "Speed");
    let p_i = doc.add_parameter(AnimatorParameterType::Int, "Combo");
    let p_b = doc.add_parameter(AnimatorParameterType::Bool, "Grounded");
    let p_t = doc.add_parameter(AnimatorParameterType::Trigger, "Attack");

    // Type-specific default normalization.
    doc.set_parameter_default(p_i, 2.7, false);
    assert!((doc.controller().parameters[p_i as usize].default_value - 3.0).abs() < 1e-4);
    doc.set_parameter_default(p_b, 5.0, false);
    assert!((doc.controller().parameters[p_b as usize].default_value - 1.0).abs() < 1e-4);
    doc.set_parameter_default(p_t, 1.0, false);
    assert!((doc.controller().parameters[p_t as usize].default_value - 0.0).abs() < 1e-4);
    doc.set_parameter_default(p_f, 1.25, false);
    assert!((doc.controller().parameters[p_f as usize].default_value - 1.25).abs() < 1e-4);

    // Condition mode validation helper.
    assert!(AnimatorConditionMode::is_valid_for_param(
        AnimatorParameterType::Bool,
        AnimatorConditionMode::If
    ));
    assert!(!AnimatorConditionMode::is_valid_for_param(
        AnimatorParameterType::Bool,
        AnimatorConditionMode::Greater
    ));
    assert!(AnimatorConditionMode::is_valid_for_param(
        AnimatorParameterType::Float,
        AnimatorConditionMode::Less
    ));
    assert!(!AnimatorConditionMode::is_valid_for_param(
        AnimatorParameterType::Float,
        AnimatorConditionMode::If
    ));
    assert!(AnimatorConditionMode::is_valid_for_param(
        AnimatorParameterType::Int,
        AnimatorConditionMode::Equals
    ));

    // Reorder parameters.
    doc.move_parameter(p_f, 1);
    assert_eq!(doc.controller().parameters[0].name, "Combo");
    assert_eq!(doc.controller().parameters[1].name, "Speed");

    // Reorder layers keeps selected_layer_index following the moved layer.
    let l1 = doc.add_layer("UpperBody");
    assert_eq!(doc.selected_layer_index(), l1);
    doc.move_layer(l1, -1);
    assert_eq!(doc.selected_layer_index(), 0);
    assert_eq!(doc.controller().layers[0].name, "UpperBody");

    // Bidirectional + self transitions + transition reordering.
    let a = doc.add_state(0, "Idle", Vec2::new(200.0, 100.0), AnimatorBlend::Clip);
    let b = doc.add_state(0, "Run", Vec2::new(440.0, 100.0), AnimatorBlend::Clip);
    let t0 = doc.add_transition(0, a, b);
    let t1 = doc.add_transition(0, b, a);
    let t2 = doc.add_transition(0, a, a);
    assert_eq!(t0, 0);
    assert_eq!(t1, 1);
    assert_eq!(t2, 2);
    doc.select(AnimatorSelection {
        kind: AnimatorSelectionKind::Transition,
        index: t2,
    });
    doc.move_transition(0, t2, -1);
    assert_eq!(doc.current_selection().index, 1);
    assert_eq!(doc.controller().layers[0].transitions[1].from, a);
    assert_eq!(doc.controller().layers[0].transitions[1].to, a);
}

// ============================================================================
// 1:1 Ports of tests/animator_controller_test.cc
// ============================================================================

#[test]
fn animator_controller_misplaced_parameter_type_still_makes_trigger() {
    let src = r#"[manimator]
format = 2

[[parameter]]
name = "attack"
[parameter.props]
type = "trigger"
default = 0.0

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Idle"
default = true
[state.props]
clip = "Armature|Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Idle"
[transition.props]
conditions = [["attack", "if", 0.0]]
"#;
    let (ctrl, warnings) = AnimatorController::parse_str(src).unwrap();
    assert_eq!(ctrl.parameters.len(), 1);
    assert_eq!(ctrl.parameters[0].name, "attack");
    assert_eq!(ctrl.parameters[0].param_type, AnimatorParameterType::Trigger);
    assert!(
        warnings
            .iter()
            .any(|w| w.contains("type") && w.contains("[parameter.props]")),
        "warnings: {warnings:?}"
    );
}

#[test]
fn animator_controller_misplaced_state_default_and_clip_are_found() {
    let src = r#"[manimator]
format = 2

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Move"
[state.props]
default = true
clip = "Armature|Run"
"#;
    let (ctrl, warnings) = AnimatorController::parse_str(src).unwrap();
    assert_eq!(ctrl.layers.len(), 1);
    assert_eq!(ctrl.layers[0].default_state, 0);
    assert_eq!(ctrl.layers[0].states[0].clip, "Armature|Run");
    assert!(
        warnings
            .iter()
            .any(|w| w.contains("\"default\"") && w.contains("section line")),
        "warnings: {warnings:?}"
    );
}

#[test]
fn animator_controller_unknown_keys_are_reported_with_line() {
    let src = r#"[manimator]
format = 2

[[parameter]]
name = "Speed"
speeed = 1.0
"#;
    let (_, warnings) = AnimatorController::parse_str(src).unwrap();
    assert_eq!(warnings.len(), 1);
    assert!(warnings[0].contains("unknown key \"speeed\""));
    assert!(warnings[0].contains("line 4"), "warning was: {}", warnings[0]);
}

#[test]
fn animator_controller_sanitizes_non_finite_values_and_warns_on_bad_conditions() {
    let src = r#"[manimator]
format = 2

[[parameter]]
name = "Speed"
type = "float"
default = 0.0

[[layer]]
name = "Base"
[layer.props]
weight = 1e40

[[state]]
layer = "Base"
name = "Idle"
default = true
speed = 1e40
[state.props]
clip = "Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Idle"
[transition.props]
duration = 1e40
conditions = [["Speed", ">", 0.5], ["Speed"], ["Speed", "greater"]]
"#;
    let (ctrl, warnings) = AnimatorController::parse_str(src).unwrap();
    assert_eq!(ctrl.layers.len(), 1);
    assert!(ctrl.layers[0].weight.is_finite());
    assert!(ctrl.layers[0].states[0].speed.is_finite());
    assert!(ctrl.layers[0].transitions[0].duration.is_finite());
    assert!(warnings.iter().any(|w| w.contains("unknown operator")));
    assert!(warnings.iter().any(|w| w.contains("fewer than 2")));
    assert!(warnings.iter().any(|w| w.contains("missing a threshold")));
}

// ============================================================================
// AnimatorDoc Extras: InspectAsset hook, AutoLayout, Blend Trees, Snapshot, RPC
// ============================================================================

#[test]
fn animator_inspect_asset_hook_populates_clips_nodes_and_clip_warnings() {
    let mut doc = AnimatorDoc::new();
    doc.open_controller("res://anims/hero.manim", AnimatorController::default_template());
    doc.set_model("res://models/hero.glb");
    assert!(doc.needs_model_info_refresh());

    // Exact InspectModel JSON format from mercury/introspection/introspection.cc.
    let inspect_json = json!({
        "path": "res://models/hero.glb",
        "type": "Model",
        "bounds": { "min": [-0.5, 0.0, -0.5], "max": [0.5, 1.8, 0.5] },
        "nodes": [
            { "name": "Armature", "parent": -1, "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] },
            { "name": "Hips", "parent": 0, "position": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] },
            { "name": "", "parent": 1 }
        ],
        "clips": [
            { "name": "Armature|Idle", "duration": 1.2 },
            { "name": "Armature|Run", "duration": 0.8 }
        ]
    })
    .to_string();

    doc.populate_from_inspect_asset_json(&inspect_json).unwrap();
    assert!(!doc.needs_model_info_refresh());
    assert_eq!(doc.available_clips(), &["Armature|Idle", "Armature|Run"]);
    assert_eq!(doc.available_nodes(), &["Armature", "Hips"]);

    // Suffix match after '|' ("Idle" matches "Armature|Idle") produces no missing-clip warning.
    doc.set_state_clip(0, 0, "Idle");
    assert!(
        !doc.warnings().iter().any(|w| w.contains("not found in model")),
        "unexpected warnings: {:?}",
        doc.warnings()
    );

    // Missing clip produces warning.
    doc.set_state_clip(0, 0, "DoesNotExist");
    assert!(
        doc.warnings()
            .iter()
            .any(|w| w.contains("DoesNotExist") && w.contains("not found in model"))
    );

    // Loop settings use available_clips when turning off loop_all.
    doc.set_loop_all(false);
    assert!(!doc.controller().loop_all);
    assert!(doc.controller().is_looping("Armature|Idle"));
    assert!(doc.controller().is_looping("Armature|Run"));
    doc.set_clip_looping("Armature|Run", false);
    assert!(doc.controller().is_looping("Armature|Idle"));
    assert!(!doc.controller().is_looping("Armature|Run"));
    doc.set_root_motion_node("Hips");
    assert_eq!(doc.controller().root_motion_node, "Hips");
}

#[test]
fn animator_auto_layout_blend_trees_and_state_json_snapshot() {
    let mut doc = AnimatorDoc::new();
    doc.open_controller("res://anims/loco.manim", AnimatorController::default_template());
    doc.set_available_model_info(
        "res://models/bot.glb",
        vec!["Idle".to_owned(), "Walk".to_owned(), "Run".to_owned()],
        vec!["Root".to_owned()],
    );
    doc.set_model("res://models/bot.glb");
    doc.set_available_model_info(
        "res://models/bot.glb",
        vec!["Idle".to_owned(), "Walk".to_owned(), "Run".to_owned()],
        vec!["Root".to_owned()],
    );

    let p_x = doc.add_parameter(AnimatorParameterType::Float, "VelX");
    let p_y = doc.add_parameter(AnimatorParameterType::Float, "VelY");
    assert_eq!(p_x, 0);
    assert_eq!(p_y, 1);

    // Single clip -> 2D blend tree migrates clip into first BlendMotion.
    doc.set_state_clip(0, 0, "Idle");
    doc.set_state_blend(0, 0, AnimatorBlend::TwoDFreeform);
    assert_eq!(doc.controller().layers[0].states[0].motions.len(), 1);
    assert_eq!(doc.controller().layers[0].states[0].motions[0].clip, "Idle");
    doc.set_state_parameter(0, 0, "VelX");
    doc.set_state_parameter_y(0, 0, "VelY");
    let m1 = doc.add_blend_motion(0, 0, "Run");
    doc.set_blend_motion_position(0, 0, m1, Vec2::new(0.0, 1.0), false);
    doc.set_blend_motion_time_scale(0, 0, m1, 1.25, false);

    // Add connected + disconnected states and verify BFS auto_layout.
    let s1 = doc.add_state(0, "Jump", Vec2::new(0.0, 0.0), AnimatorBlend::Clip);
    let s2 = doc.add_state(0, "Dead", Vec2::new(0.0, 0.0), AnimatorBlend::Clip);
    let tr = doc.add_transition(0, 0, s1);
    let c0 = doc.add_condition(0, tr);
    doc.set_condition(0, tr, c0, "VelY", AnimatorConditionMode::Greater, 0.5);
    doc.set_transition_exit_time_combined(0, tr, true, 0.85);

    doc.auto_layout(0);
    assert_eq!(doc.entry_pos(0), DEFAULT_ENTRY_POS);
    assert_eq!(doc.any_state_pos(0), DEFAULT_ANY_STATE_POS);
    // Depth 0 (Idle) -> x=300, Depth 1 (Jump) -> x=540, Unreachable (Dead) -> depth 2 -> x=780.
    assert!((doc.state_pos(0, 0).x - 300.0).abs() < 1e-4);
    assert!((doc.state_pos(0, s1).x - 540.0).abs() < 1e-4);
    assert!((doc.state_pos(0, s2).x - 780.0).abs() < 1e-4);

    // Verify UI JSON snapshot has every field expected by mercury-editor/src/ffi.rs.
    let snap = doc.to_state_json(
        &["res://anims/loco.manim".to_owned()],
        &["res://models/bot.glb".to_owned()],
    );
    assert_eq!(snap["open"], true);
    assert_eq!(snap["path"], "res://anims/loco.manim");
    assert_eq!(snap["dirty"], true);
    assert_eq!(snap["can_undo"], true);
    assert_eq!(snap["selected_layer"], 0);
    assert_eq!(snap["entry_pos"], json!([60.0, 120.0]));
    assert_eq!(snap["any_state_pos"], json!([60.0, 260.0]));
    assert_eq!(snap["parameters"][0]["type"], "Float");
    assert_eq!(snap["states"][0]["blend"], "2D Freeform Directional");
    assert_eq!(snap["transitions"][0]["conditions"][0]["mode"], "Greater (>)");
    assert_eq!(snap["transitions"][0]["has_exit_time"], true);
    assert!((snap["transitions"][0]["exit_time"].as_f64().unwrap() - 0.85).abs() < 1e-4);
}

#[test]
fn animator_rpc_inspect_or_edit_round_trips_and_validates() {
    let tmp = TempDir::new().unwrap();
    let res = inspect_or_edit_animator_rpc(
        tmp.path(),
        &json!({
            "path": "res://anims/hero.manim",
            "create": true,
            "ops": [
                {
                    "op": "set_model",
                    "model": "res://models/hero.glb",
                    "loop_clips": ["Idle", "Run"]
                },
                {
                    "op": "set_parameter",
                    "name": "Speed",
                    "type": "float",
                    "default": 0.0
                },
                {
                    "op": "set_state",
                    "name": "Idle",
                    "clip": "Idle",
                    "default": true
                },
                {
                    "op": "set_state",
                    "name": "Run",
                    "clip": "Run"
                },
                {
                    "op": "add_transition",
                    "from": "Idle",
                    "to": "Run",
                    "duration": 0.2,
                    "conditions": [["Speed", "greater", 0.1]]
                }
            ]
        }),
    );
    assert!(res.ok, "{}", res.result);
    assert_eq!(res.result["saved"], true);
    assert_eq!(res.result["model"], "res://models/hero.glb");
    assert_eq!(res.result["loop_all"], false);
    assert_eq!(res.result["parameters"].as_array().unwrap().len(), 1);
    assert_eq!(res.result["layers"][0]["states"].as_array().unwrap().len(), 2);
    assert_eq!(
        res.result["layers"][0]["transitions"].as_array().unwrap().len(),
        1
    );
    assert!(res.result["warnings"].as_array().unwrap().is_empty());

    // Re-inspect without ops reads back cleanly.
    let inspected = inspect_or_edit_animator_rpc(
        tmp.path(),
        &json!({ "path": "res://anims/hero.manim" }),
    );
    assert!(inspected.ok, "{}", inspected.result);
    assert_eq!(
        inspected.result["layers"][0]["transitions"][0]["conditions"][0]["mode"],
        "greater"
    );

    // Path traversal is rejected.
    let escaped = inspect_or_edit_animator_rpc(
        tmp.path(),
        &json!({ "path": "res://../escape.manim", "create": true }),
    );
    assert!(!escaped.ok);
}

// ============================================================================
// 1:1 Ports of tests/input_actions_test.cc
// ============================================================================

#[test]
fn input_actions_serialize_then_parse_gives_same_actions() {
    let desc = sample_actions();
    let text = serialize_input_actions(&desc);
    let (parsed, warnings) = parse_input_actions(&text).unwrap();
    assert!(warnings.is_empty(), "warnings: {warnings:?}");
    assert_eq!(parsed, desc);
}

#[test]
fn input_actions_parses_files_without_map_sections() {
    let source = r#"[minput]
format = 2
editor_version = "1.0.0"

[[action]]
name = "Player/Jump"
type = "button"
[action.props]
bindings = ["<Keyboard>/space"]

[[action]]
control = "vector2"
name = "Look"
type = "passthrough"
[action.props]
bindings = "<Mouse>/delta"
"#;
    let (desc, _) = parse_input_actions(source).unwrap();
    assert_eq!(desc.maps, vec!["Player", ""]);
    assert_eq!(desc.actions.len(), 2);
    assert_eq!(desc.actions[1].full_name(), "Look");
    assert_eq!(desc.actions[1].action_type, InputActionType::PassThrough);
    assert!(desc.actions[1].vector2);
    assert_eq!(desc.actions[1].bindings, vec!["<Mouse>/delta"]);
}

#[test]
fn input_actions_known_control_paths_are_valid() {
    let paths = known_control_paths();
    assert!(paths.iter().any(|p| p == "<Keyboard>/space"));
    assert!(paths.iter().any(|p| p == "<Gamepad>/buttonSouth"));
    assert!(paths.iter().any(|p| p == "<Mouse>/delta"));
    for p in paths {
        assert!(p.starts_with('<'), "{p}");
        assert!(validate_control_path(p).is_ok(), "path failed validation: {p}");
    }
    // Aliases validate too.
    assert!(validate_control_path("<Pointer>/delta").is_ok());
    assert!(validate_control_path("<XInputController>/buttonSouth").is_ok());
    assert!(validate_control_path("<DualShockGamepad>/leftStick").is_ok());
    // Typos produce helpful suggestions.
    let err = validate_control_path("<Keyboard>/spce").unwrap_err();
    assert_eq!(err.1.as_deref(), Some("<Keyboard>/space"));
}

#[test]
fn input_actions_codegen_makes_identifiers() {
    assert_eq!(input_action_identifier("move left"), "MoveLeft");
    assert_eq!(input_action_identifier("fire-2"), "Fire2");
    assert_eq!(input_action_identifier("2d look"), "_2dLook");
    assert_eq!(input_action_identifier(""), "Default");
    assert_eq!(to_snake_case("GameInput"), "game_input");
    assert_eq!(to_snake_case("FPSController"), "fps_controller");
}

#[test]
fn input_actions_codegen_generates_one_class_per_map() {
    let generated = generate_input_actions_cpp(
        &sample_actions(),
        "GameInput",
        "res://input/actions.minput",
    );
    assert!(generated.errors.is_empty());
    let s = &generated.source;
    assert!(s.contains("struct GameInput"));
    assert!(s.contains("struct PlayerActions"));
    assert!(s.contains("Mercury::InputAction* Jump;"));
    assert!(s.contains("static constexpr std::string_view kPlayerJump = \"Player/Jump\";"));
    assert!(s.contains("static constexpr std::string_view kUISubmit = \"UI/Submit\";"));
    assert!(s.contains("void Enable(Mercury::InputActionAsset& asset) const"));
    assert!(s.contains("asset.EnableMap(\"Player\")"));
}

#[test]
fn input_actions_codegen_sanitizes_control_characters_in_source_path() {
    let generated = generate_input_actions_cpp(
        &sample_actions(),
        "GameInput",
        "res://bad\npath\r\t.minput",
    );
    assert!(generated.errors.is_empty());
    assert!(!generated.source.contains('\r'));
    assert!(
        generated
            .source
            .contains("// Generated by Mercury from res://bad path  .minput.")
    );
}

#[test]
fn input_actions_codegen_reports_name_collisions() {
    let desc = InputActionsDesc {
        maps: vec!["Player".to_owned(), "player!".to_owned(), "GameInput".to_owned()],
        actions: vec![
            InputActionDesc {
                map: "Player".to_owned(),
                name: "Fire 1".to_owned(),
                ..InputActionDesc::default()
            },
            InputActionDesc {
                map: "Player".to_owned(),
                name: "fire-1".to_owned(),
                ..InputActionDesc::default()
            },
            InputActionDesc {
                map: "Player".to_owned(),
                name: "enable".to_owned(),
                ..InputActionDesc::default()
            },
        ],
        header: String::new(),
        class_name: String::new(),
    };
    let generated = generate_input_actions_cpp(&desc, "GameInput", "x");
    assert_eq!(generated.errors.len(), 4, "errors: {:?}", generated.errors);
}

/// Exact byte-for-byte parity test against the real `examples/roll_a_ball`
/// `.minput` and checked-in `Source/Generated/game_input.h`!
#[test]
fn input_actions_codegen_roll_a_ball_header_is_byte_identical() {
    let root = repo_root().join("examples/roll_a_ball");
    let minput = fs::read_to_string(root.join("Content/Input/actions.minput")).unwrap();
    let expected_header =
        fs::read_to_string(root.join("Source/Generated/game_input.h")).unwrap();

    let (desc, warnings) = parse_input_actions(&minput).unwrap();
    assert!(warnings.is_empty(), "warnings: {warnings:?}");
    let class_name = if desc.class_name.is_empty() {
        "GameInput"
    } else {
        desc.class_name.as_str()
    };
    let generated =
        generate_input_actions_cpp(&desc, class_name, "res://Content/Input/actions.minput");
    assert!(generated.errors.is_empty(), "errors: {:?}", generated.errors);
    assert_eq!(generated.source, expected_header);

    // And the .minput survives canonical serialize/parse round trip identically.
    let serialized = serialize_input_actions(&desc);
    let (again, _) = parse_input_actions(&serialized).unwrap();
    assert_eq!(serialize_input_actions(&again), serialized);
}

// ============================================================================
// InputActionsDoc Editing, Undo/Redo, Header Generation & UI Snapshot Tests
// ============================================================================

#[test]
fn input_actions_doc_full_editing_undo_redo_and_save() {
    let tmp = TempDir::new().unwrap();
    let minput_abs = tmp.path().join("Content/Input/actions.minput");
    save_input_actions(
        &minput_abs,
        &InputActionsDesc::default_template(DEFAULT_INPUT_HEADER_V2),
    )
    .unwrap();

    let mut doc = InputActionsDoc::with_project_root(tmp.path());
    doc.set_default_generated_dir("res://Source/Generated/");
    doc.open("res://Content/Input/actions.minput").unwrap();
    assert!(doc.is_open());
    assert!(!doc.is_dirty());
    assert_eq!(doc.selected_map(), "Player");
    assert!(!doc.is_project_actions());
    doc.set_as_project_actions();
    assert!(doc.is_project_actions());

    // Add & rename map.
    let ui_idx = doc.add_map("UI");
    assert_eq!(ui_idx, 1);
    assert!(doc.rename_map("UI", "Menu"));
    assert_eq!(doc.selected_map(), "Menu");

    // Add action, rename with slash sanitization, change type, add bindings & composites.
    let act_idx = doc.add_action("Menu");
    assert!(act_idx >= 0);
    let final_name = doc.set_action_name(act_idx, "Navigate/Menu", true);
    assert_eq!(final_name, "NavigateMenu");
    doc.set_action_type(act_idx, InputActionType::Value);
    doc.set_action_vector2(act_idx, true);
    doc.set_binding_path(act_idx, 0, "<Gamepad>/dpad", false);

    let comp_idx = doc.add_composite(act_idx);
    assert_eq!(comp_idx, 0);
    doc.add_composite_part_path(act_idx, comp_idx, 0);
    doc.set_composite_part_path(act_idx, comp_idx, 0, 0, "<Keyboard>/upArrow", false);
    doc.add_composite_part_path(act_idx, comp_idx, 1);
    doc.set_composite_part_path(act_idx, comp_idx, 1, 0, "<Keyboard>/downArrow", false);

    // Usage snippet reflects class name & value type.
    assert_eq!(
        doc.action_usage_snippet(act_idx),
        "GetInputActions()->Find(GameInput::kMenuNavigateMenu)->ReadValue<glm::vec2>()"
    );

    // Duplicate & delete selected.
    doc.select(InputSelection {
        kind: InputSelectionKind::Action,
        action: act_idx,
        index: -1,
    });
    doc.duplicate_selected();
    assert_eq!(doc.actions_of("Menu").len(), 2);
    doc.delete_selected();
    assert_eq!(doc.actions_of("Menu").len(), 1);

    // Undo restores the deleted duplicate, redo deletes it again.
    assert!(doc.can_undo());
    doc.undo();
    assert_eq!(doc.actions_of("Menu").len(), 2);
    assert!(doc.can_redo());
    doc.redo();
    assert_eq!(doc.actions_of("Menu").len(), 1);

    // Switching action back to Button clears vector2.
    doc.set_action_type(act_idx, InputActionType::Button);
    assert!(!doc.desc().actions[act_idx as usize].vector2);

    // Save writes both .minput and generated C++ header.
    doc.save().unwrap();
    assert!(!doc.is_dirty());
    let header_text =
        fs::read_to_string(tmp.path().join("Source/Generated/game_input.h")).unwrap();
    assert!(header_text.contains("struct MenuActions"));
    assert!(header_text.contains("Mercury::InputAction* NavigateMenu;"));

    // Verify UI state JSON snapshot matches mercury-editor/src/ffi.rs `InputActionsState`.
    let snap = doc.to_state_json(&["res://Content/Input/actions.minput".to_owned()]);
    assert_eq!(snap["open"], true);
    assert_eq!(snap["path"], "res://Content/Input/actions.minput");
    assert_eq!(snap["dirty"], false);
    assert_eq!(snap["is_project_actions"], true);
    assert_eq!(snap["class_name"], "GameInput");
    assert_eq!(snap["header"], DEFAULT_INPUT_HEADER_V2);
    assert!(snap["known_controls"].as_array().unwrap().len() > 50);
    assert_eq!(snap["files"], json!(["res://Content/Input/actions.minput"]));
}

// ============================================================================
// 1:1 Ports of manage_input_actions RPC tests (authoring_project_test.cc)
// ============================================================================

#[test]
fn input_actions_rpc_ops_round_trip_atomic_rollback_and_create_file() {
    let tmp = TempDir::new().unwrap();
    let mut ctx = InputProjectContext::v2(tmp.path(), "");

    // Create file from template when project has no actions path yet.
    let created = manage_input_actions_rpc(
        &mut ctx,
        &json!({ "ops": [{ "op": "create_file" }] }),
    );
    assert!(created.ok, "{}", created.result);
    assert_eq!(created.result["path"], "res://Content/Input/actions.minput");
    assert_eq!(ctx.input_actions_path, "res://Content/Input/actions.minput");
    assert_eq!(created.result["header_written"], true);
    assert!(tmp.path().join("Source/Generated/game_input.h").exists());

    // Batch add map, action, binding, composite.
    let written = manage_input_actions_rpc(
        &mut ctx,
        &json!({
            "ops": [
                { "op": "add_map", "map": "Enemies" },
                { "op": "add_action", "map": "Enemies", "name": "Patrol", "type": "value", "vector2": true },
                { "op": "add_binding", "map": "Enemies", "name": "Patrol", "path": "<Gamepad>/leftStick" },
                {
                    "op": "add_composite",
                    "map": "Enemies",
                    "name": "Patrol",
                    "up": ["<Keyboard>/w"],
                    "down": ["<Keyboard>/s"],
                    "left": ["<Keyboard>/a"],
                    "right": ["<Keyboard>/d"]
                }
            ]
        }),
    );
    assert!(written.ok, "{}", written.result);
    assert_eq!(written.result["header_written"], true);

    // Read-only call returns the persisted state.
    let read = manage_input_actions_rpc(&mut ctx, &json!({}));
    assert!(read.ok);
    let maps = read.result["maps"].as_array().unwrap();
    assert!(maps.iter().any(|m| m == "Enemies"));

    // Failed batch leaves file byte-identical and returns typo suggestion.
    let minput_abs = tmp.path().join("Content/Input/actions.minput");
    let before = fs::read_to_string(&minput_abs).unwrap();
    let failed = manage_input_actions_rpc(
        &mut ctx,
        &json!({
            "ops": [
                { "op": "add_map", "map": "RpcAtomic" },
                { "op": "add_action", "map": "Playr", "name": "Jump", "type": "button" }
            ]
        }),
    );
    assert!(!failed.ok);
    assert!(failed.result["error"].as_str().unwrap().contains("unknown map"));
    assert_eq!(failed.result["suggestion"], "Player");
    assert_eq!(failed.result["operation"], 1);
    assert_eq!(fs::read_to_string(&minput_abs).unwrap(), before);

    // Header identifier collision surfaces header_errors and leaves header untouched.
    let header_abs = tmp.path().join("Source/Generated/game_input.h");
    let header_before = fs::read_to_string(&header_abs).unwrap();
    let collision = manage_input_actions_rpc(
        &mut ctx,
        &json!({
            "ops": [
                { "op": "add_action", "map": "Player", "name": "Fire 1", "type": "button" },
                { "op": "add_action", "map": "Player", "name": "fire-1", "type": "button" }
            ]
        }),
    );
    assert!(!collision.ok);
    assert!(!collision.result["header_errors"].as_array().unwrap().is_empty());
    assert_eq!(collision.result["header_written"], false);
    assert_eq!(fs::read_to_string(&header_abs).unwrap(), header_before);

    // remove_binding, remove_action, remove_map, set_header all work atomically.
    let edited = manage_input_actions_rpc(
        &mut ctx,
        &json!({
            "ops": [
                { "op": "remove_action", "map": "Player", "name": "Fire 1" },
                { "op": "remove_action", "map": "Player", "name": "fire-1" },
                { "op": "remove_binding", "map": "Enemies", "name": "Patrol", "path": "<Gamepad>/leftStick" },
                { "op": "remove_map", "map": "Enemies" },
                { "op": "set_header", "header": "res://Source/Generated/my_input.h", "class_name": "MyInput" }
            ]
        }),
    );
    assert!(edited.ok, "{}", edited.result);
    assert_eq!(edited.result["class_name"], "MyInput");
    assert_eq!(edited.result["header"], "res://Source/Generated/my_input.h");
    assert_eq!(edited.result["header_written"], true);
    let custom_hdr = fs::read_to_string(tmp.path().join("Source/Generated/my_input.h")).unwrap();
    assert!(custom_hdr.contains("struct MyInput"));

    // create_file picks actions2.minput when actions.minput already exists on disk.
    let mut ctx2 = InputProjectContext::v2(tmp.path(), "");
    let created2 = manage_input_actions_rpc(
        &mut ctx2,
        &json!({ "ops": [{ "op": "create_file" }] }),
    );
    assert!(created2.ok, "{}", created2.result);
    assert_eq!(
        created2.result["path"],
        "res://Content/Input/actions2.minput"
    );
}

#[test]
fn input_actions_doc_coalescing_in_memory_rpc_and_security() {
    let tmp = TempDir::new().unwrap();
    let mut doc = InputActionsDoc::with_project_root(tmp.path());
    assert_eq!(doc.to_state_json(&[])["open"], false);
    assert!(doc.open("res://../../etc/passwd").is_err());

    doc.open_desc(
        "res://Content/Input/actions.minput",
        InputActionsDesc::default_template(DEFAULT_INPUT_HEADER_V2),
    );
    let orig_binding = doc.desc().actions[0].bindings[0].clone();

    // Coalesced edits produce exactly one undo step.
    doc.begin_edit();
    doc.set_binding_path(0, 0, "<Gamepad>/rightStick", true);
    doc.set_binding_path(0, 0, "<Gamepad>/dpad", true);
    doc.commit_edit();
    assert_eq!(doc.desc().actions[0].bindings[0], "<Gamepad>/dpad");
    doc.undo();
    assert_eq!(doc.desc().actions[0].bindings[0], orig_binding);
    assert!(!doc.can_undo());

    // In-memory apply_rpc_ops pushes a single undo checkpoint.
    let resp = doc.apply_rpc_ops(&[
        json!({ "op": "add_map", "map": "Vehicle" }),
        json!({ "op": "add_action", "map": "Vehicle", "name": "Throttle", "type": "value" }),
    ]);
    assert!(resp.ok, "{}", resp.result);
    assert!(doc.desc().maps.iter().any(|m| m == "Vehicle"));
    doc.undo();
    assert!(!doc.desc().maps.iter().any(|m| m == "Vehicle"));

    // Composite part removal, header toggling, and delete_map.
    doc.remove_composite_part_path(0, 0, 0, 1);
    assert_eq!(doc.desc().actions[0].composites[0].up, vec!["<Keyboard>/w"]);
    doc.set_generate_header(false);
    assert!(doc.desc().header.is_empty());
    doc.set_class_name("CustomInput", false);
    doc.set_generate_header(true);
    assert!(doc.desc().header.ends_with("custom_input.h"));
    doc.delete_map("Player");
    assert!(doc.desc().maps.is_empty());
    assert!(doc.desc().actions.is_empty());
}

#[test]
fn animator_doc_in_memory_rpc_layer_guards_and_closed_snapshot() {
    let tmp = TempDir::new().unwrap();
    let mut doc = AnimatorDoc::with_project_root(tmp.path());
    assert_eq!(doc.to_state_json(&[], &[])["open"], false);
    assert!(doc.open("res://../../etc/passwd").is_err());

    doc.open_controller(
        "res://anims/test.manim",
        AnimatorController::default_template(),
    );
    // Cannot remove the sole layer or rename a state to "Any State".
    doc.remove_layer(0);
    assert_eq!(doc.controller().layers.len(), 1);
    assert!(!doc.rename_state(0, 0, "Any State"));

    // Parameter type change normalizes defaults.
    let pi = doc.add_parameter(AnimatorParameterType::Float, "Val");
    doc.set_parameter_default(pi, 2.6, false);
    doc.set_parameter_type(pi, AnimatorParameterType::Int);
    assert!((doc.controller().parameters[pi as usize].default_value - 3.0).abs() < 1e-4);
    doc.set_parameter_type(pi, AnimatorParameterType::Bool);
    assert!((doc.controller().parameters[pi as usize].default_value - 1.0).abs() < 1e-4);
    doc.set_parameter_type(pi, AnimatorParameterType::Trigger);
    assert!((doc.controller().parameters[pi as usize].default_value - 0.0).abs() < 1e-4);

    // In-memory apply_rpc_ops with object-form conditions, set_transition, remove_transition.
    let resp = doc.apply_rpc_ops(&[
        json!({ "op": "set_layer", "name": "Upper", "weight": 0.5, "blending": "additive" }),
        json!({ "op": "set_state", "layer": "Upper", "name": "Aim", "clip": "Aim", "default": true }),
        json!({ "op": "set_state", "layer": "Upper", "name": "Fire", "clip": "Fire" }),
        json!({
            "op": "set_transition",
            "layer": "Upper",
            "from": "Aim",
            "to": "Fire",
            "duration": 0.1,
            "fixed_duration": false,
            "offset": 0.25,
            "conditions": [{ "parameter": "Val", "mode": "if" }]
        }),
    ]);
    assert!(resp.ok, "{}", resp.result);
    assert_eq!(doc.controller().layers.len(), 2);
    assert!(doc.controller().layers[1].additive);
    assert_eq!(doc.controller().layers[1].transitions.len(), 1);
    assert!(!doc.controller().layers[1].transitions[0].fixed_duration);

    // Single undo rolls back the whole RPC batch.
    doc.undo();
    assert_eq!(doc.controller().layers.len(), 1);
}
