// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::{BTreeMap, BTreeSet};
use std::path::Path;

use flatbuffers::FlatBufferBuilder;
use mercury_fbs::{
    AnimatorBlendType, AnimatorConditionMode, AnimatorParamType, CookedAnimatorCondition,
    CookedAnimatorConditionArgs, CookedAnimatorController, CookedAnimatorControllerArgs,
    CookedAnimatorLayer, CookedAnimatorLayerArgs, CookedAnimatorParameter,
    CookedAnimatorParameterArgs, CookedAnimatorState, CookedAnimatorStateArgs,
    CookedAnimatorTransition, CookedAnimatorTransitionArgs, CookedBlendMotion,
    CookedBlendMotionArgs, Vec2, cooked_animator_controller_buffer_has_identifier,
    finish_cooked_animator_controller_buffer, root_as_cooked_animator_controller,
};
use mercury_mtext::{
    Section, Value, find_key, get_bool_key, get_float_key, get_string_key,
};

use crate::error::{CookError, Result};
use crate::fbs_util::make_resource_ref;

fn finite_or(val: f64, fallback: f32) -> f32 {
    let f = val as f32;
    if f.is_finite() { f } else { fallback }
}

fn to_float(value: Option<&Value>, fallback: f32) -> f32 {
    let Some(val) = value else {
        return fallback;
    };
    match val {
        Value::Bool(b) => {
            if *b {
                1.0
            } else {
                0.0
            }
        }
        _ => val
            .to_float()
            .map(|f| finite_or(f, fallback))
            .unwrap_or(fallback),
    }
}

fn read_pos(section: &Section, key: &str) -> Option<(f32, f32)> {
    let val = find_key(section, key)?;
    match val {
        Value::Vec2(v) if v.x.is_finite() && v.y.is_finite() => Some((v.x, v.y)),
        Value::Array(arr) if arr.len() >= 2 => {
            Some((to_float(Some(&arr[0]), 0.0), to_float(Some(&arr[1]), 0.0)))
        }
        _ => None,
    }
}

struct ParsedParam {
    name: String,
    param_type: AnimatorParamType,
    default_value: f32,
}

struct ParsedMotion {
    clip: String,
    threshold: f32,
    position: (f32, f32),
    time_scale: f32,
}

struct ParsedState {
    name: String,
    speed: f32,
    speed_parameter: String,
    blend: AnimatorBlendType,
    clip: String,
    parameter: String,
    parameter_y: String,
    motions: Vec<ParsedMotion>,
    editor_pos: Option<(f32, f32)>,
}

struct ParsedCondition {
    parameter: String,
    parameter_idx: i32,
    mode: AnimatorConditionMode,
    threshold: f32,
}

struct ParsedTransition {
    from_state: i32,
    to_state: i32,
    duration: f32,
    fixed_duration: bool,
    offset: f32,
    has_exit_time: bool,
    exit_time: f32,
    conditions: Vec<ParsedCondition>,
}

struct ParsedLayer {
    name: String,
    weight: f32,
    additive: bool,
    states: Vec<ParsedState>,
    default_state: i32,
    transitions: Vec<ParsedTransition>,
    entry_pos: Option<(f32, f32)>,
    any_state_pos: Option<(f32, f32)>,
}

impl ParsedLayer {
    fn new(name: String) -> Self {
        Self {
            name,
            weight: 1.0,
            additive: false,
            states: Vec::new(),
            default_state: 0,
            transitions: Vec::new(),
            entry_pos: None,
            any_state_pos: None,
        }
    }
}

/// Result of cooking a `.manim` file.
#[derive(Debug, Clone)]
pub struct CookedAnimatorOutput {
    pub bytes: Vec<u8>,
    pub model_dependency: Option<String>,
}

/// Cooks a `.manim` source string into a verified `CookedAnimatorController` (`"MANM"`) FlatBuffers binary.
pub fn cook_animator(source: &str, source_path: &Path) -> Result<CookedAnimatorOutput> {
    let doc = mercury_mtext::parse(source).map_err(|e| CookError::MtextParse {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    let format_version = doc
        .find("manim")
        .map(|h| h.attributes.get_int("format", 2).max(1) as u32)
        .unwrap_or(2);

    let mut model_path = String::new();
    let mut loop_all = true;
    let mut loop_clips: BTreeSet<String> = BTreeSet::new();
    let mut root_motion_node = String::new();
    let mut parameters: Vec<ParsedParam> = Vec::new();
    let mut layers: Vec<ParsedLayer> = Vec::new();
    let mut layer_index: BTreeMap<String, usize> = BTreeMap::new();

    // Pass 1: create named layers up front so states/transitions always find them.
    for section in &doc.sections {
        if section.tag != "layer" {
            continue;
        }
        let name = get_string_key(section, "name", "");
        let idx = *layer_index.entry(name.clone()).or_insert_with(|| {
            let idx = layers.len();
            layers.push(ParsedLayer::new(name));
            idx
        });
        let layer = &mut layers[idx];
        layer.weight = finite_or(get_float_key(section, "weight", 1.0), 1.0);
        layer.additive = get_string_key(section, "blending", "") == "additive";
        layer.entry_pos = read_pos(section, "entry_pos");
        layer.any_state_pos = read_pos(section, "any_state_pos");
    }

    let get_or_add_layer = |layer_name: String,
                            layers: &mut Vec<ParsedLayer>,
                            layer_index: &mut BTreeMap<String, usize>|
     -> usize {
        *layer_index.entry(layer_name.clone()).or_insert_with(|| {
            let idx = layers.len();
            layers.push(ParsedLayer::new(layer_name));
            idx
        })
    };

    // Pass 2: model, parameters, states.
    for section in &doc.sections {
        match section.tag.as_str() {
            "model" => {
                if let Some(m) = find_key(section, "model") {
                    match m {
                        Value::ResourceRef(p) => model_path = p.clone(),
                        Value::String(s) => model_path = s.clone(),
                        _ => {}
                    }
                }
                if let Some(loops) = find_key(section, "loop_clips") {
                    loop_all = false;
                    if let Some(arr) = loops.as_array() {
                        for item in arr {
                            if let Some(s) = item.as_str() {
                                loop_clips.insert(s.to_owned());
                            }
                        }
                    }
                }
                root_motion_node = get_string_key(section, "root_motion_node", "");
            }
            "parameter" => {
                let name = get_string_key(section, "name", "");
                let ty = get_string_key(section, "type", "float");
                let param_type = match ty.as_str() {
                    "int" => AnimatorParamType::Int,
                    "bool" => AnimatorParamType::Bool,
                    "trigger" => AnimatorParamType::Trigger,
                    _ => AnimatorParamType::Float,
                };
                let default_value = to_float(find_key(section, "default"), 0.0);
                parameters.push(ParsedParam {
                    name,
                    param_type,
                    default_value,
                });
            }
            "state" => {
                let lname = get_string_key(section, "layer", "");
                let lidx = get_or_add_layer(lname, &mut layers, &mut layer_index);
                let layer = &mut layers[lidx];

                let blend = match get_string_key(section, "blend", "").as_str() {
                    "1d" => AnimatorBlendType::Blend1D,
                    "2d_simple" => AnimatorBlendType::Blend2DSimple,
                    "2d_freeform" => AnimatorBlendType::Blend2DFreeform,
                    "2d_cartesian" => AnimatorBlendType::Blend2DCartesian,
                    _ => AnimatorBlendType::Clip,
                };
                let mut motions = Vec::new();
                if let Some(Value::Array(arr)) = find_key(section, "motions") {
                    for item in arr {
                        if let Some(parts) = item.as_array() {
                            if parts.is_empty() {
                                continue;
                            }
                            let clip = parts[0].as_str().unwrap_or("").to_owned();
                            let threshold = if parts.len() > 1 {
                                to_float(Some(&parts[1]), 0.0)
                            } else {
                                0.0
                            };
                            let position = if parts.len() > 3 {
                                (
                                    to_float(Some(&parts[2]), 0.0),
                                    to_float(Some(&parts[3]), 0.0),
                                )
                            } else {
                                (0.0, 0.0)
                            };
                            let time_scale = if parts.len() > 4 {
                                to_float(Some(&parts[4]), 1.0)
                            } else {
                                1.0
                            };
                            motions.push(ParsedMotion {
                                clip,
                                threshold,
                                position,
                                time_scale,
                            });
                        }
                    }
                }
                if get_bool_key(section, "default", false) {
                    layer.default_state = layer.states.len() as i32;
                }
                layer.states.push(ParsedState {
                    name: get_string_key(section, "name", ""),
                    speed: finite_or(get_float_key(section, "speed", 1.0), 1.0),
                    speed_parameter: get_string_key(section, "speed_parameter", ""),
                    blend,
                    clip: get_string_key(section, "clip", ""),
                    parameter: get_string_key(section, "parameter", ""),
                    parameter_y: get_string_key(section, "parameter_y", ""),
                    motions,
                    editor_pos: read_pos(section, "editor_pos"),
                });
            }
            _ => {}
        }
    }

    // Parameter name -> index map for pre-resolved condition indices.
    let param_indices: BTreeMap<&str, i32> = parameters
        .iter()
        .enumerate()
        .map(|(i, p)| (p.name.as_str(), i as i32))
        .collect();

    // Pass 3: transitions (once all states exist).
    for section in &doc.sections {
        if section.tag != "transition" {
            continue;
        }
        let lname = get_string_key(section, "layer", "");
        let lidx = get_or_add_layer(lname, &mut layers, &mut layer_index);
        let layer = &mut layers[lidx];

        let find_state = |states: &[ParsedState], target: &str| -> i32 {
            states
                .iter()
                .position(|s| s.name == target)
                .map(|i| i as i32)
                .unwrap_or(-2)
        };

        let from = get_string_key(section, "from", "");
        let to = get_string_key(section, "to", "");
        let from_state = if from == "Any State" {
            -1
        } else {
            find_state(&layer.states, &from)
        };
        let to_state = find_state(&layer.states, &to);
        if from_state == -2 || to_state < 0 {
            return Err(CookError::InvalidAsset {
                kind: "manim",
                path: source_path.to_path_buf(),
                message: format!(
                    "line {}: transition {} -> {} names a missing state",
                    section.line, from, to
                ),
            });
        }

        let mut conditions = Vec::new();
        if let Some(Value::Array(arr)) = find_key(section, "conditions") {
            for item in arr {
                if let Some(parts) = item.as_array() {
                    if parts.len() < 2 {
                        continue;
                    }
                    let param = parts[0].as_str().unwrap_or("").to_owned();
                    let mode_str = parts[1].as_str().unwrap_or("if");
                    let mode = match mode_str {
                        "ifnot" => AnimatorConditionMode::IfNot,
                        "greater" => AnimatorConditionMode::Greater,
                        "less" => AnimatorConditionMode::Less,
                        "equals" => AnimatorConditionMode::Equals,
                        "notequal" => AnimatorConditionMode::NotEqual,
                        _ => AnimatorConditionMode::If,
                    };
                    let threshold = if parts.len() > 2 {
                        to_float(Some(&parts[2]), 0.0)
                    } else {
                        0.0
                    };
                    let parameter_idx = param_indices.get(param.as_str()).copied().unwrap_or(-1);
                    conditions.push(ParsedCondition {
                        parameter: param,
                        parameter_idx,
                        mode,
                        threshold,
                    });
                }
            }
        }

        layer.transitions.push(ParsedTransition {
            from_state,
            to_state,
            duration: finite_or(get_float_key(section, "duration", 0.25), 0.25),
            fixed_duration: get_bool_key(section, "fixed_duration", true),
            offset: finite_or(get_float_key(section, "offset", 0.0), 0.0),
            has_exit_time: get_bool_key(section, "has_exit_time", false),
            exit_time: finite_or(get_float_key(section, "exit_time", 1.0), 1.0),
            conditions,
        });
    }

    // Build FlatBuffer
    let mut fbb = FlatBufferBuilder::with_capacity(1024);
    let model_ref = make_resource_ref(&mut fbb, &model_path);
    let loop_clips_vec = (!loop_clips.is_empty()).then(|| {
        let v: Vec<_> = loop_clips.iter().map(|s| fbb.create_string(s)).collect();
        fbb.create_vector(&v)
    });
    let root_motion_off =
        (!root_motion_node.is_empty()).then(|| fbb.create_string(&root_motion_node));

    let params_vec = (!parameters.is_empty()).then(|| {
        let mut v = Vec::with_capacity(parameters.len());
        for p in &parameters {
            let name = fbb.create_string(&p.name);
            v.push(CookedAnimatorParameter::create(
                &mut fbb,
                &CookedAnimatorParameterArgs {
                    name: Some(name),
                    param_type: p.param_type,
                    default_value: p.default_value,
                },
            ));
        }
        fbb.create_vector(&v)
    });

    let layers_vec = (!layers.is_empty()).then(|| {
        let mut fbs_layers = Vec::with_capacity(layers.len());
        for layer in &layers {
            let lname = fbb.create_string(&layer.name);
            let states = (!layer.states.is_empty()).then(|| {
                let mut fbs_states = Vec::with_capacity(layer.states.len());
                for st in &layer.states {
                    let sname = fbb.create_string(&st.name);
                    let speed_param = (!st.speed_parameter.is_empty())
                        .then(|| fbb.create_string(&st.speed_parameter));
                    let clip = (!st.clip.is_empty()).then(|| fbb.create_string(&st.clip));
                    let parameter =
                        (!st.parameter.is_empty()).then(|| fbb.create_string(&st.parameter));
                    let parameter_y =
                        (!st.parameter_y.is_empty()).then(|| fbb.create_string(&st.parameter_y));
                    let motions = (!st.motions.is_empty()).then(|| {
                        let mut fbs_motions = Vec::with_capacity(st.motions.len());
                        for m in &st.motions {
                            let mclip = fbb.create_string(&m.clip);
                            let pos = Vec2::new(m.position.0, m.position.1);
                            fbs_motions.push(CookedBlendMotion::create(
                                &mut fbb,
                                &CookedBlendMotionArgs {
                                    clip: Some(mclip),
                                    threshold: m.threshold,
                                    position: Some(&pos),
                                    time_scale: m.time_scale,
                                },
                            ));
                        }
                        fbb.create_vector(&fbs_motions)
                    });
                    let editor_pos = st.editor_pos.map(|(x, y)| Vec2::new(x, y));
                    fbs_states.push(CookedAnimatorState::create(
                        &mut fbb,
                        &CookedAnimatorStateArgs {
                            name: Some(sname),
                            speed: st.speed,
                            speed_parameter: speed_param,
                            blend: st.blend,
                            clip,
                            parameter,
                            parameter_y,
                            motions,
                            has_editor_pos: editor_pos.is_some(),
                            editor_pos: editor_pos.as_ref(),
                        },
                    ));
                }
                fbb.create_vector(&fbs_states)
            });

            let transitions = (!layer.transitions.is_empty()).then(|| {
                let mut fbs_trans = Vec::with_capacity(layer.transitions.len());
                for tr in &layer.transitions {
                    let conds = (!tr.conditions.is_empty()).then(|| {
                        let mut fbs_conds = Vec::with_capacity(tr.conditions.len());
                        for c in &tr.conditions {
                            let pname = fbb.create_string(&c.parameter);
                            fbs_conds.push(CookedAnimatorCondition::create(
                                &mut fbb,
                                &CookedAnimatorConditionArgs {
                                    parameter: Some(pname),
                                    parameter_idx: c.parameter_idx,
                                    mode: c.mode,
                                    threshold: c.threshold,
                                },
                            ));
                        }
                        fbb.create_vector(&fbs_conds)
                    });
                    fbs_trans.push(CookedAnimatorTransition::create(
                        &mut fbb,
                        &CookedAnimatorTransitionArgs {
                            from_state: tr.from_state,
                            to_state: tr.to_state,
                            duration: tr.duration,
                            fixed_duration: tr.fixed_duration,
                            offset: tr.offset,
                            has_exit_time: tr.has_exit_time,
                            exit_time: tr.exit_time,
                            conditions: conds,
                        },
                    ));
                }
                fbb.create_vector(&fbs_trans)
            });

            let entry_pos = layer.entry_pos.map(|(x, y)| Vec2::new(x, y));
            let any_state_pos = layer.any_state_pos.map(|(x, y)| Vec2::new(x, y));
            fbs_layers.push(CookedAnimatorLayer::create(
                &mut fbb,
                &CookedAnimatorLayerArgs {
                    name: Some(lname),
                    weight: layer.weight,
                    additive: layer.additive,
                    states,
                    default_state: layer.default_state,
                    transitions,
                    has_entry_pos: entry_pos.is_some(),
                    entry_pos: entry_pos.as_ref(),
                    has_any_state_pos: any_state_pos.is_some(),
                    any_state_pos: any_state_pos.as_ref(),
                },
            ));
        }
        fbb.create_vector(&fbs_layers)
    });

    let root = CookedAnimatorController::create(
        &mut fbb,
        &CookedAnimatorControllerArgs {
            format_version,
            model: model_ref,
            loop_all,
            loop_clips: loop_clips_vec,
            root_motion_node: root_motion_off,
            parameters: params_vec,
            layers: layers_vec,
        },
    );
    finish_cooked_animator_controller_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_animator_controller_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "manim",
            path: source_path.to_path_buf(),
            message: "missing MANM file identifier".to_owned(),
        });
    }
    root_as_cooked_animator_controller(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "manim",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(CookedAnimatorOutput {
        bytes,
        model_dependency: (!model_path.is_empty()).then_some(model_path),
    })
}
