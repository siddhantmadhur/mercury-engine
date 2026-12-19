// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `.manim` (Animator Controller) data model, `mercury-mtext`
//! round-trip serialization, editor document with undo/redo and auto-layout,
//! `InspectAsset` model introspection hook, UI state JSON snapshot, and
//! `inspect_or_edit_animator` RPC handler.
//!
//! Mirrors C++:
//! - `mercury/animation/animator_controller.{h,cc}`
//! - `editor/animator_window.{h,cc}`
//! - `editor/ffi/mercury_editor_ffi.cc` (`me_anim_*`)
//! - `editor/rpc/tools/authoring_m5.cc` (`inspect_or_edit_animator`)

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::fs;
use std::path::{Path, PathBuf};

use glam::Vec2;
use mercury_mtext::{
    Document, KeySpec, Section, Value, check_keys, find_key, get_bool_key, get_float_key,
    get_string_key, parse, save_file, write,
};
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};
use thiserror::Error;

use crate::input_actions::resolve_res_path;

/// File extension for animator controller assets.
pub const ANIMATOR_EXTENSION: &str = ".manim";

/// Default Entry node position in graph-space coordinates.
pub const DEFAULT_ENTRY_POS: Vec2 = Vec2::new(60.0, 120.0);
/// Default Any State node position in graph-space coordinates.
pub const DEFAULT_ANY_STATE_POS: Vec2 = Vec2::new(60.0, 260.0);

const MAX_UNDO_DEPTH: usize = 100;

const MODEL_KEYS: KeySpec<'static> = KeySpec {
    tag: "model",
    attributes: &[],
    properties: &["model", "loop_clips", "root_motion_node"],
    open_properties: false,
};

const PARAMETER_KEYS: KeySpec<'static> = KeySpec {
    tag: "parameter",
    attributes: &["name", "type", "default"],
    properties: &[],
    open_properties: false,
};

const LAYER_KEYS: KeySpec<'static> = KeySpec {
    tag: "layer",
    attributes: &["name"],
    properties: &["weight", "blending", "entry_pos", "any_state_pos"],
    open_properties: false,
};

const STATE_KEYS: KeySpec<'static> = KeySpec {
    tag: "state",
    attributes: &["layer", "name", "speed", "default"],
    properties: &[
        "clip",
        "blend",
        "parameter",
        "parameter_y",
        "motions",
        "speed_parameter",
        "editor_pos",
    ],
    open_properties: false,
};

const TRANSITION_KEYS: KeySpec<'static> = KeySpec {
    tag: "transition",
    attributes: &["layer", "from", "to"],
    properties: &[
        "duration",
        "fixed_duration",
        "offset",
        "has_exit_time",
        "exit_time",
        "conditions",
    ],
    open_properties: false,
};

/// Errors returned by `.manim` parsing, validation, or file I/O.
#[derive(Debug, Error)]
pub enum AnimatorError {
    #[error("parse error: {0}")]
    Parse(String),
    #[error("validation error: {0}")]
    Validation(String),
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("mtext error: {0}")]
    Mtext(#[from] mercury_mtext::MtextError),
    #[error("invalid JSON: {0}")]
    Json(#[from] serde_json::Error),
    #[error("invalid path: {0}")]
    InvalidPath(String),
    #[error("no project root configured")]
    NoProject,
    #[error("no animator file is open")]
    NotOpen,
}

// --------------------------------------------------- Animator Data Model ---

/// Parameter type in an [`AnimatorController`].
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AnimatorParameterType {
    #[default]
    Float,
    Int,
    Bool,
    Trigger,
}

impl AnimatorParameterType {
    pub const fn as_mtext_str(self) -> &'static str {
        match self {
            Self::Float => "float",
            Self::Int => "int",
            Self::Bool => "bool",
            Self::Trigger => "trigger",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::Float => "Float",
            Self::Int => "Int",
            Self::Bool => "Bool",
            Self::Trigger => "Trigger",
        }
    }

    pub fn from_mtext_str(s: &str) -> Option<Self> {
        match s {
            "float" => Some(Self::Float),
            "int" => Some(Self::Int),
            "bool" => Some(Self::Bool),
            "trigger" => Some(Self::Trigger),
            _ => None,
        }
    }

    pub const fn from_type_id(type_id: i32) -> Self {
        match type_id {
            1 => Self::Int,
            2 => Self::Bool,
            3 => Self::Trigger,
            _ => Self::Float,
        }
    }

    pub const fn to_type_id(self) -> i32 {
        match self {
            Self::Float => 0,
            Self::Int => 1,
            Self::Bool => 2,
            Self::Trigger => 3,
        }
    }
}

/// Named parameter driving transitions and blend trees.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AnimatorParameter {
    pub name: String,
    #[serde(rename = "type")]
    pub param_type: AnimatorParameterType,
    pub default_value: f32,
}

impl Default for AnimatorParameter {
    fn default() -> Self {
        Self {
            name: String::new(),
            param_type: AnimatorParameterType::Float,
            default_value: 0.0,
        }
    }
}

/// One motion entry inside a blend tree state.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct BlendMotion {
    pub clip: String,
    pub threshold: f32,
    pub position: Vec2,
    pub time_scale: f32,
}

impl Default for BlendMotion {
    fn default() -> Self {
        Self {
            clip: String::new(),
            threshold: 0.0,
            position: Vec2::ZERO,
            time_scale: 1.0,
        }
    }
}

/// Blending mode of an [`AnimatorState`].
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AnimatorBlend {
    #[default]
    Clip,
    OneD,
    TwoDSimple,
    TwoDFreeform,
    TwoDCartesian,
}

impl AnimatorBlend {
    /// Returns the `blend` property string written to `.manim` (`None` for single clip).
    pub const fn as_mtext_str(self) -> Option<&'static str> {
        match self {
            Self::Clip => None,
            Self::OneD => Some("1d"),
            Self::TwoDSimple => Some("2d_simple"),
            Self::TwoDFreeform => Some("2d_freeform"),
            Self::TwoDCartesian => Some("2d_cartesian"),
        }
    }

    /// Returns the RPC string (`"clip"`, `"1d"`, `"2d_simple"`, `"2d_freeform"`, `"2d_cartesian"`).
    pub const fn as_rpc_str(self) -> &'static str {
        match self {
            Self::Clip => "clip",
            Self::OneD => "1d",
            Self::TwoDSimple => "2d_simple",
            Self::TwoDFreeform => "2d_freeform",
            Self::TwoDCartesian => "2d_cartesian",
        }
    }

    /// Returns the UI label matching `AnimatorWindow::BlendModeLabel`.
    pub const fn label(self) -> &'static str {
        match self {
            Self::Clip => "Single Clip",
            Self::OneD => "1D Blend Tree",
            Self::TwoDSimple => "2D Simple Directional",
            Self::TwoDFreeform => "2D Freeform Directional",
            Self::TwoDCartesian => "2D Freeform Cartesian",
        }
    }

    pub fn from_rpc_str(s: &str) -> Option<Self> {
        match s {
            "" | "clip" => Some(Self::Clip),
            "1d" => Some(Self::OneD),
            "2d_simple" => Some(Self::TwoDSimple),
            "2d_freeform" => Some(Self::TwoDFreeform),
            "2d_cartesian" => Some(Self::TwoDCartesian),
            _ => None,
        }
    }

    pub const fn to_int(self) -> i32 {
        match self {
            Self::Clip => 0,
            Self::OneD => 1,
            Self::TwoDSimple => 2,
            Self::TwoDFreeform => 3,
            Self::TwoDCartesian => 4,
        }
    }
}

/// A single state node inside an [`AnimatorLayer`].
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AnimatorState {
    pub name: String,
    pub speed: f32,
    pub speed_parameter: String,
    pub blend: AnimatorBlend,
    pub clip: String,
    pub parameter: String,
    pub parameter_y: String,
    pub motions: Vec<BlendMotion>,
    pub editor_pos: Option<Vec2>,
}

impl Default for AnimatorState {
    fn default() -> Self {
        Self {
            name: String::new(),
            speed: 1.0,
            speed_parameter: String::new(),
            blend: AnimatorBlend::Clip,
            clip: String::new(),
            parameter: String::new(),
            parameter_y: String::new(),
            motions: Vec::new(),
            editor_pos: None,
        }
    }
}

/// Comparison operator for an [`AnimatorCondition`].
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AnimatorConditionMode {
    #[default]
    If,
    IfNot,
    Greater,
    Less,
    Equals,
    NotEqual,
}

impl AnimatorConditionMode {
    pub const fn as_mtext_str(self) -> &'static str {
        match self {
            Self::If => "if",
            Self::IfNot => "ifnot",
            Self::Greater => "greater",
            Self::Less => "less",
            Self::Equals => "equals",
            Self::NotEqual => "notequal",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::If => "If (true)",
            Self::IfNot => "If Not (false)",
            Self::Greater => "Greater (>)",
            Self::Less => "Less (<)",
            Self::Equals => "Equals (==)",
            Self::NotEqual => "Not Equal (!=)",
        }
    }

    pub fn from_mtext_str(s: &str) -> Option<Self> {
        match s {
            "if" => Some(Self::If),
            "ifnot" => Some(Self::IfNot),
            "greater" => Some(Self::Greater),
            "less" => Some(Self::Less),
            "equals" => Some(Self::Equals),
            "notequal" => Some(Self::NotEqual),
            _ => None,
        }
    }

    pub const fn from_mode_id(mode_id: i32) -> Self {
        match mode_id {
            1 => Self::IfNot,
            2 => Self::Greater,
            3 => Self::Less,
            4 => Self::Equals,
            5 => Self::NotEqual,
            _ => Self::If,
        }
    }

    pub const fn to_mode_id(self) -> i32 {
        match self {
            Self::If => 0,
            Self::IfNot => 1,
            Self::Greater => 2,
            Self::Less => 3,
            Self::Equals => 4,
            Self::NotEqual => 5,
        }
    }

    /// Returns whether `self` is valid for a parameter of `param_type`.
    ///
    /// Mirrors `AnimatorWindow::IsModeValidForParam`.
    pub const fn is_valid_for_param(param_type: AnimatorParameterType, mode: Self) -> bool {
        match param_type {
            AnimatorParameterType::Bool | AnimatorParameterType::Trigger => {
                matches!(mode, Self::If | Self::IfNot)
            }
            AnimatorParameterType::Float => matches!(mode, Self::Greater | Self::Less),
            AnimatorParameterType::Int => {
                matches!(
                    mode,
                    Self::Greater | Self::Less | Self::Equals | Self::NotEqual
                )
            }
        }
    }

    /// Default condition operator for a parameter (mirrors `AnimatorWindow::DefaultModeForParam`).
    pub const fn default_for_param(param: Option<&AnimatorParameter>) -> Self {
        let Some(p) = param else {
            return Self::If;
        };
        match p.param_type {
            AnimatorParameterType::Float | AnimatorParameterType::Int => Self::Greater,
            AnimatorParameterType::Bool | AnimatorParameterType::Trigger => Self::If,
        }
    }
}

/// One guard condition on an [`AnimatorTransition`].
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct AnimatorCondition {
    pub parameter: String,
    pub mode: AnimatorConditionMode,
    pub threshold: f32,
}

/// Transition edge between two states (`from == -1` denotes `Any State`).
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AnimatorTransition {
    /// Source state index, or `-1` for `Any State`.
    pub from: i32,
    /// Target state index.
    pub to: i32,
    pub duration: f32,
    pub fixed_duration: bool,
    pub offset: f32,
    pub has_exit_time: bool,
    pub exit_time: f32,
    pub conditions: Vec<AnimatorCondition>,
}

impl Default for AnimatorTransition {
    fn default() -> Self {
        Self {
            from: -1,
            to: 0,
            duration: 0.25,
            fixed_duration: true,
            offset: 0.0,
            has_exit_time: false,
            exit_time: 1.0,
            conditions: Vec::new(),
        }
    }
}

/// A state-machine layer inside an [`AnimatorController`].
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AnimatorLayer {
    pub name: String,
    pub weight: f32,
    pub additive: bool,
    pub states: Vec<AnimatorState>,
    pub default_state: i32,
    pub transitions: Vec<AnimatorTransition>,
    pub entry_pos: Option<Vec2>,
    pub any_state_pos: Option<Vec2>,
}

impl Default for AnimatorLayer {
    fn default() -> Self {
        Self {
            name: String::new(),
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

/// Pure data representation of a `.manim` Animator Controller.
///
/// Mirrors `Mercury::AnimatorController`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AnimatorController {
    pub parameters: Vec<AnimatorParameter>,
    pub layers: Vec<AnimatorLayer>,
    pub model: String,
    pub loop_clips: BTreeSet<String>,
    pub loop_all: bool,
    pub root_motion_node: String,
}

impl Default for AnimatorController {
    fn default() -> Self {
        Self {
            parameters: Vec::new(),
            layers: Vec::new(),
            model: String::new(),
            loop_clips: BTreeSet::new(),
            loop_all: true,
            root_motion_node: String::new(),
        }
    }
}

fn finite_or(value: f64, fallback: f32) -> f32 {
    let f = value as f32;
    if f.is_finite() { f } else { fallback }
}

fn value_to_f32(value: Option<&Value>, fallback: f32) -> f32 {
    let Some(val) = value else {
        return fallback;
    };
    if let Value::Bool(b) = val {
        return if *b { 1.0 } else { 0.0 };
    }
    if let Some(f) = val.to_float() {
        return finite_or(f, fallback);
    }
    fallback
}

fn read_pos(section: &Section, key: &str) -> Option<Vec2> {
    let val = find_key(section, key)?;
    if let Some(v) = val.as_vec2() {
        if v.x.is_finite() && v.y.is_finite() {
            return Some(v);
        }
        return None;
    }
    if let Some(arr) = val.as_array()
        && arr.len() >= 2
    {
        return Some(Vec2::new(
            value_to_f32(Some(&arr[0]), 0.0),
            value_to_f32(Some(&arr[1]), 0.0),
        ));
    }
    None
}

fn write_pos(p: Vec2) -> Value {
    Value::Array(vec![
        Value::Float(f64::from(p.x)),
        Value::Float(f64::from(p.y)),
    ])
}

fn check_section(section: &Section, spec: &KeySpec<'_>, warnings: &mut Vec<String>) {
    for issue in check_keys(section, spec) {
        warnings.push(issue.message());
    }
}

impl AnimatorController {
    /// Creates the default template matching `Templates::CreateAnimatorController`:
    /// a `Base` layer with `Idle` as default state and standard node positions.
    pub fn default_template() -> Self {
        let idle = AnimatorState {
            name: "Idle".to_owned(),
            editor_pos: Some(Vec2::new(300.0, 120.0)),
            ..AnimatorState::default()
        };
        let base = AnimatorLayer {
            name: "Base".to_owned(),
            weight: 1.0,
            entry_pos: Some(DEFAULT_ENTRY_POS),
            any_state_pos: Some(DEFAULT_ANY_STATE_POS),
            states: vec![idle],
            default_state: 0,
            ..AnimatorLayer::default()
        };
        Self {
            layers: vec![base],
            ..Self::default()
        }
    }

    pub fn is_looping(&self, clip: &str) -> bool {
        self.loop_all || self.loop_clips.contains(clip)
    }

    pub fn set_loop_all(&mut self, loop_all: bool) {
        self.loop_all = loop_all;
        if self.loop_all {
            self.loop_clips.clear();
        }
    }

    pub fn set_loop_clips(&mut self, clips: BTreeSet<String>) {
        self.loop_all = false;
        self.loop_clips = clips;
    }

    /// Loads and parses a `.manim` file from disk.
    pub fn load(path: impl AsRef<Path>) -> Result<(Self, Vec<String>), AnimatorError> {
        let path = path.as_ref();
        let text = fs::read_to_string(path).map_err(|source| AnimatorError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        Self::parse_str(&text)
    }

    /// Parses `.manim` `mtext` text, returning the controller and any non-fatal warnings.
    ///
    /// Mirrors `Mercury::AnimatorController::FromString`.
    pub fn parse_str(text: &str) -> Result<(Self, Vec<String>), AnimatorError> {
        let document = parse(text).map_err(|e| AnimatorError::Parse(e.to_string()))?;
        let mut controller = Self::default();
        let mut warnings = Vec::new();
        let mut layer_index: BTreeMap<String, usize> = BTreeMap::new();

        let ensure_layer = |name: String,
                            layers: &mut Vec<AnimatorLayer>,
                            layer_index: &mut BTreeMap<String, usize>|
         -> usize {
            if let Some(&idx) = layer_index.get(&name) {
                return idx;
            }
            let idx = layers.len();
            layer_index.insert(name.clone(), idx);
            layers.push(AnimatorLayer {
                name,
                ..AnimatorLayer::default()
            });
            idx
        };

        // Pass 1: Read every [[layer]] up front so weight/blending apply even if
        // states precede their layer section in canonical TOML order.
        for section in &document.sections {
            if section.tag != "layer" {
                continue;
            }
            check_section(section, &LAYER_KEYS, &mut warnings);
            let name = get_string_key(section, "name", "");
            let idx = ensure_layer(name, &mut controller.layers, &mut layer_index);
            let layer = &mut controller.layers[idx];
            layer.weight = finite_or(get_float_key(section, "weight", 1.0), 1.0);
            layer.additive = get_string_key(section, "blending", "") == "additive";
            layer.entry_pos = read_pos(section, "entry_pos");
            layer.any_state_pos = read_pos(section, "any_state_pos");
        }

        // Pass 2: Read [[model]], [[parameter]], and [[state]].
        for section in &document.sections {
            match section.tag.as_str() {
                "model" => {
                    check_section(section, &MODEL_KEYS, &mut warnings);
                    if let Some(model_val) = find_key(section, "model") {
                        if let Some(res) = model_val.as_resource_ref() {
                            controller.model = res.to_owned();
                        }
                        if let Some(s) = model_val.as_str() {
                            controller.model = s.to_owned();
                        }
                    }
                    if let Some(loops) = find_key(section, "loop_clips") {
                        controller.loop_all = false;
                        if let Some(arr) = loops.as_array() {
                            for item in arr {
                                if let Some(s) = item.as_str() {
                                    controller.loop_clips.insert(s.to_owned());
                                }
                            }
                        }
                    }
                    controller.root_motion_node = get_string_key(section, "root_motion_node", "");
                }
                "parameter" => {
                    check_section(section, &PARAMETER_KEYS, &mut warnings);
                    let name = get_string_key(section, "name", "");
                    let type_str = get_string_key(section, "type", "float");
                    let param_type = AnimatorParameterType::from_mtext_str(&type_str)
                        .unwrap_or(AnimatorParameterType::Float);
                    let default_value = value_to_f32(find_key(section, "default"), 0.0);
                    controller.parameters.push(AnimatorParameter {
                        name,
                        param_type,
                        default_value,
                    });
                }
                "state" => {
                    check_section(section, &STATE_KEYS, &mut warnings);
                    let layer_name = get_string_key(section, "layer", "");
                    let li = ensure_layer(layer_name, &mut controller.layers, &mut layer_index);
                    let blend_str = get_string_key(section, "blend", "");
                    let blend = match blend_str.as_str() {
                        "1d" => AnimatorBlend::OneD,
                        "2d_simple" => AnimatorBlend::TwoDSimple,
                        "2d_freeform" => AnimatorBlend::TwoDFreeform,
                        "2d_cartesian" => AnimatorBlend::TwoDCartesian,
                        _ => AnimatorBlend::Clip,
                    };
                    let mut motions = Vec::new();
                    if let Some(arr) = find_key(section, "motions").and_then(Value::as_array) {
                        for item in arr {
                            let Some(parts) = item.as_array() else {
                                continue;
                            };
                            if parts.is_empty() {
                                continue;
                            }
                            let mut motion = BlendMotion {
                                clip: parts[0].as_str().unwrap_or("").to_owned(),
                                ..BlendMotion::default()
                            };
                            if parts.len() > 1 {
                                motion.threshold = value_to_f32(Some(&parts[1]), 0.0);
                            }
                            if parts.len() > 3 {
                                motion.position = Vec2::new(
                                    value_to_f32(Some(&parts[2]), 0.0),
                                    value_to_f32(Some(&parts[3]), 0.0),
                                );
                            }
                            if parts.len() > 4 {
                                motion.time_scale = value_to_f32(Some(&parts[4]), 1.0);
                            }
                            motions.push(motion);
                        }
                    }
                    let state = AnimatorState {
                        name: get_string_key(section, "name", ""),
                        speed: finite_or(get_float_key(section, "speed", 1.0), 1.0),
                        speed_parameter: get_string_key(section, "speed_parameter", ""),
                        blend,
                        clip: get_string_key(section, "clip", ""),
                        parameter: get_string_key(section, "parameter", ""),
                        parameter_y: get_string_key(section, "parameter_y", ""),
                        motions,
                        editor_pos: read_pos(section, "editor_pos"),
                    };
                    let layer = &mut controller.layers[li];
                    if get_bool_key(section, "default", false) {
                        layer.default_state = layer.states.len() as i32;
                    }
                    layer.states.push(state);
                }
                _ => {}
            }
        }

        // Pass 3: Transitions name their states, so resolve them now.
        for section in &document.sections {
            if section.tag != "transition" {
                continue;
            }
            check_section(section, &TRANSITION_KEYS, &mut warnings);
            let layer_name = get_string_key(section, "layer", "");
            let li = ensure_layer(layer_name, &mut controller.layers, &mut layer_index);
            let layer = &mut controller.layers[li];

            let find_state = |states: &[AnimatorState], name: &str| -> i32 {
                states
                    .iter()
                    .position(|s| s.name == name)
                    .map(|i| i as i32)
                    .unwrap_or(-2)
            };

            let from_name = get_string_key(section, "from", "");
            let to_name = get_string_key(section, "to", "");
            let from = if from_name == "Any State" {
                -1
            } else {
                find_state(&layer.states, &from_name)
            };
            let to = find_state(&layer.states, &to_name);
            if from == -2 || to < 0 {
                return Err(AnimatorError::Validation(format!(
                    "{}: transition {} -> {} names a missing state",
                    section.line, from_name, to_name
                )));
            }

            let mut conditions = Vec::new();
            if let Some(arr) = find_key(section, "conditions").and_then(Value::as_array) {
                for item in arr {
                    let Some(parts) = item.as_array() else {
                        continue;
                    };
                    if parts.len() < 2 {
                        continue;
                    }
                    let parameter = parts[0].as_str().unwrap_or("").to_owned();
                    let mode_str = parts[1].as_str().unwrap_or("if");
                    let mode = AnimatorConditionMode::from_mtext_str(mode_str)
                        .unwrap_or(AnimatorConditionMode::If);
                    let threshold = if parts.len() > 2 {
                        value_to_f32(Some(&parts[2]), 0.0)
                    } else {
                        0.0
                    };
                    conditions.push(AnimatorCondition {
                        parameter,
                        mode,
                        threshold,
                    });
                }
            }

            layer.transitions.push(AnimatorTransition {
                from,
                to,
                duration: finite_or(get_float_key(section, "duration", 0.25), 0.25),
                fixed_duration: get_bool_key(section, "fixed_duration", true),
                offset: finite_or(get_float_key(section, "offset", 0.0), 0.0),
                has_exit_time: get_bool_key(section, "has_exit_time", false),
                exit_time: finite_or(get_float_key(section, "exit_time", 1.0), 1.0),
                conditions,
            });
        }

        // Pass 4: Collect semantic warnings matching C++ AnimatorController::FromString.
        let param_names: Vec<&str> = controller
            .parameters
            .iter()
            .map(|p| p.name.as_str())
            .collect();
        let is_known_param = |name: &str| name.is_empty() || param_names.contains(&name);

        for section in &document.sections {
            if section.tag == "state" {
                let state_name = get_string_key(section, "name", "");
                for key in ["parameter", "parameter_y", "speed_parameter"] {
                    let pname = get_string_key(section, key, "");
                    if !is_known_param(&pname) {
                        warnings.push(format!(
                            "line {}: state \"{}\" names undeclared parameter \"{}\"",
                            section.line, state_name, pname
                        ));
                    }
                }
                if get_string_key(section, "clip", "").is_empty()
                    && find_key(section, "motions").is_none()
                {
                    warnings.push(format!(
                        "line {}: state \"{}\" has no clip or motions",
                        section.line, state_name
                    ));
                }
            } else if section.tag == "transition"
                && let Some(arr) = find_key(section, "conditions").and_then(Value::as_array)
            {
                const VALID_MODES: &[&str] =
                    &["if", "ifnot", "greater", "less", "equals", "notequal"];
                const THRESHOLD_MODES: &[&str] = &["greater", "less", "equals", "notequal"];
                for item in arr {
                    let Some(parts) = item.as_array() else {
                        warnings.push(format!(
                            "line {}: transition condition must be a non-empty array \
                             ([parameter, mode] or [parameter, mode, threshold])",
                            section.line
                        ));
                        continue;
                    };
                    if parts.is_empty() {
                        warnings.push(format!(
                            "line {}: transition condition must be a non-empty array \
                             ([parameter, mode] or [parameter, mode, threshold])",
                            section.line
                        ));
                        continue;
                    }
                    let pname = parts[0].as_str().unwrap_or("");
                    if parts.len() < 2 {
                        warnings.push(format!(
                            "line {}: transition condition for \"{}\" has fewer than \
                             2 elements (expected [parameter, mode] or \
                             [parameter, mode, threshold])",
                            section.line, pname
                        ));
                    } else {
                        let mode = parts[1].as_str().unwrap_or("");
                        if !VALID_MODES.contains(&mode) {
                            warnings.push(format!(
                                "line {}: transition condition for \"{}\" has unknown \
                                 operator \"{}\" (valid: if, ifnot, greater, less, \
                                 equals, notequal)",
                                section.line, pname, mode
                            ));
                        } else if THRESHOLD_MODES.contains(&mode) && parts.len() < 3 {
                            warnings.push(format!(
                                "line {}: transition condition for \"{}\" with operator \
                                 \"{}\" is missing a threshold value",
                                section.line, pname, mode
                            ));
                        }
                        if parts.len() > 3 {
                            warnings.push(format!(
                                "line {}: transition condition for \"{}\" has {} \
                                 elements (expected 2 or 3)",
                                section.line,
                                pname,
                                parts.len()
                            ));
                        }
                    }
                    if !is_known_param(pname) {
                        warnings.push(format!(
                            "line {}: transition condition names undeclared parameter \"{}\"",
                            section.line, pname
                        ));
                    }
                }
            }
        }

        Ok((controller, warnings))
    }

    /// Converts this controller into a canonical [`mercury_mtext::Document`].
    pub fn to_mtext_document(&self) -> Document {
        let mut doc = Document::new();
        doc.add("manimator").attributes.set("format", 2_i64);

        if !self.model.is_empty() || !self.loop_all || !self.root_motion_node.is_empty() {
            let section = doc.add("model");
            if !self.model.is_empty() {
                section
                    .properties
                    .set("model", Value::ResourceRef(self.model.clone()));
            }
            if !self.loop_all {
                let clips: Vec<Value> = self
                    .loop_clips
                    .iter()
                    .cloned()
                    .map(Value::String)
                    .collect();
                section.properties.set("loop_clips", Value::Array(clips));
            }
            if !self.root_motion_node.is_empty() {
                section
                    .properties
                    .set("root_motion_node", self.root_motion_node.clone());
            }
        }

        for param in &self.parameters {
            let section = doc.add("parameter");
            section.attributes.set("name", param.name.clone());
            section
                .attributes
                .set("type", param.param_type.as_mtext_str());
            match param.param_type {
                AnimatorParameterType::Float => {
                    section
                        .attributes
                        .set("default", Value::Float(f64::from(param.default_value)));
                }
                AnimatorParameterType::Int => {
                    section
                        .attributes
                        .set("default", Value::Int(param.default_value as i64));
                }
                AnimatorParameterType::Bool => {
                    section
                        .attributes
                        .set("default", Value::Bool(param.default_value != 0.0));
                }
                AnimatorParameterType::Trigger => {}
            }
        }

        for layer in &self.layers {
            {
                let section = doc.add("layer");
                section.attributes.set("name", layer.name.clone());
                section
                    .properties
                    .set("weight", Value::Float(f64::from(layer.weight)));
                section.properties.set(
                    "blending",
                    if layer.additive {
                        "additive"
                    } else {
                        "override"
                    },
                );
                if let Some(pos) = layer.entry_pos {
                    section.properties.set("entry_pos", write_pos(pos));
                }
                if let Some(pos) = layer.any_state_pos {
                    section.properties.set("any_state_pos", write_pos(pos));
                }
            }

            for (i, state) in layer.states.iter().enumerate() {
                let section = doc.add("state");
                section.attributes.set("layer", layer.name.clone());
                section.attributes.set("name", state.name.clone());
                if state.speed != 1.0 {
                    section
                        .attributes
                        .set("speed", Value::Float(f64::from(state.speed)));
                }
                if i as i32 == layer.default_state {
                    section.attributes.set("default", Value::Bool(true));
                }
                if !state.speed_parameter.is_empty() {
                    section
                        .properties
                        .set("speed_parameter", state.speed_parameter.clone());
                }
                if let Some(bname) = state.blend.as_mtext_str() {
                    section.properties.set("blend", bname);
                    if !state.parameter.is_empty() {
                        section.properties.set("parameter", state.parameter.clone());
                    }
                    if !state.parameter_y.is_empty() {
                        section
                            .properties
                            .set("parameter_y", state.parameter_y.clone());
                    }
                    let motions: Vec<Value> = state
                        .motions
                        .iter()
                        .map(|m| {
                            Value::Array(vec![
                                Value::String(m.clip.clone()),
                                Value::Float(f64::from(m.threshold)),
                                Value::Float(f64::from(m.position.x)),
                                Value::Float(f64::from(m.position.y)),
                                Value::Float(f64::from(m.time_scale)),
                            ])
                        })
                        .collect();
                    section.properties.set("motions", Value::Array(motions));
                } else if !state.clip.is_empty() {
                    section.properties.set("clip", state.clip.clone());
                }
                if let Some(pos) = state.editor_pos {
                    section.properties.set("editor_pos", write_pos(pos));
                }
            }

            for tr in &layer.transitions {
                if tr.to < 0 || tr.to as usize >= layer.states.len() {
                    continue;
                }
                if tr.from >= layer.states.len() as i32 {
                    continue;
                }
                let section = doc.add("transition");
                section.attributes.set("layer", layer.name.clone());
                let from_name = if tr.from < 0 {
                    "Any State".to_owned()
                } else {
                    layer.states[tr.from as usize].name.clone()
                };
                section.attributes.set("from", from_name);
                section
                    .attributes
                    .set("to", layer.states[tr.to as usize].name.clone());
                section
                    .properties
                    .set("duration", Value::Float(f64::from(tr.duration)));
                section
                    .properties
                    .set("fixed_duration", Value::Bool(tr.fixed_duration));
                if tr.offset != 0.0 {
                    section
                        .properties
                        .set("offset", Value::Float(f64::from(tr.offset)));
                }
                section
                    .properties
                    .set("has_exit_time", Value::Bool(tr.has_exit_time));
                if tr.has_exit_time || tr.exit_time != 1.0 {
                    section
                        .properties
                        .set("exit_time", Value::Float(f64::from(tr.exit_time)));
                }
                if !tr.conditions.is_empty() {
                    let conds: Vec<Value> = tr
                        .conditions
                        .iter()
                        .map(|c| {
                            Value::Array(vec![
                                Value::String(c.parameter.clone()),
                                Value::String(c.mode.as_mtext_str().to_owned()),
                                Value::Float(f64::from(c.threshold)),
                            ])
                        })
                        .collect();
                    section.properties.set("conditions", Value::Array(conds));
                }
            }
        }

        doc
    }

    /// Serializes this controller to canonical `.manim` `mtext` format 2 text.
    pub fn save_to_string(&self) -> String {
        write(&self.to_mtext_document())
    }

    /// Atomically saves this controller to disk via `mercury-mtext`.
    pub fn save(&self, path: impl AsRef<Path>) -> Result<(), AnimatorError> {
        save_file(path, &self.to_mtext_document())?;
        Ok(())
    }
}

// --------------------------------------------------------- AnimatorDoc ---

/// Which node or edge is selected in [`AnimatorDoc`].
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AnimatorSelectionKind {
    #[default]
    None,
    State,
    Transition,
    Entry,
    AnyState,
}

impl AnimatorSelectionKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::State => "state",
            Self::Transition => "transition",
            Self::Entry => "entry",
            Self::AnyState => "any_state",
        }
    }

    pub const fn from_id(kind: i32) -> Self {
        match kind {
            1 => Self::State,
            2 => Self::Transition,
            3 => Self::Entry,
            4 => Self::AnyState,
            _ => Self::None,
        }
    }
}

/// Current selection within the active layer of [`AnimatorDoc`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct AnimatorSelection {
    pub kind: AnimatorSelectionKind,
    /// State or transition index within the selected layer (`-1` when none).
    pub index: i32,
}

impl Default for AnimatorSelection {
    fn default() -> Self {
        Self {
            kind: AnimatorSelectionKind::None,
            index: -1,
        }
    }
}

#[derive(Debug, Clone, Default)]
struct AnimatorSnapshot {
    controller: AnimatorController,
    selected_layer: i32,
    selection: AnimatorSelection,
}

/// Interactive `.manim` sub-editor document with full editing operations,
/// BFS auto-layout, undo/redo with drag coalescing, `InspectAsset` clip/bone
/// population hook, UI JSON snapshot, and RPC support.
///
/// Mirrors `Mercury::AnimatorWindow`.
#[derive(Debug, Clone)]
pub struct AnimatorDoc {
    project_root: Option<PathBuf>,
    path: String,
    controller: AnimatorController,
    dirty: bool,
    selected_layer: i32,
    selection: AnimatorSelection,
    warnings: Vec<String>,
    loaded_model_path: String,
    available_clips: Vec<String>,
    available_nodes: Vec<String>,
    undo: Vec<AnimatorSnapshot>,
    redo: Vec<AnimatorSnapshot>,
    last_committed: AnimatorSnapshot,
    edit_open: bool,
    edit_dirty: bool,
    state_revision: u64,
}

impl Default for AnimatorDoc {
    fn default() -> Self {
        Self::new()
    }
}

impl AnimatorDoc {
    pub fn new() -> Self {
        Self {
            project_root: None,
            path: String::new(),
            controller: AnimatorController::default(),
            dirty: false,
            selected_layer: 0,
            selection: AnimatorSelection::default(),
            warnings: Vec::new(),
            loaded_model_path: String::new(),
            available_clips: Vec::new(),
            available_nodes: Vec::new(),
            undo: Vec::new(),
            redo: Vec::new(),
            last_committed: AnimatorSnapshot::default(),
            edit_open: false,
            edit_dirty: false,
            state_revision: 1,
        }
    }

    pub fn with_project_root(project_root: impl Into<PathBuf>) -> Self {
        let mut doc = Self::new();
        doc.project_root = Some(project_root.into());
        doc
    }

    pub fn set_project_root(&mut self, project_root: Option<PathBuf>) {
        self.project_root = project_root;
        self.close();
    }

    pub fn project_root(&self) -> Option<&Path> {
        self.project_root.as_deref()
    }

    // ------------------------------------------------------------ Document ---

    /// Opens a `.manim` file by `res://` path inside `project_root`.
    pub fn open(&mut self, res_path: &str) -> Result<(), AnimatorError> {
        if res_path.is_empty() {
            return Err(AnimatorError::InvalidPath("empty path".to_owned()));
        }
        let root = self
            .project_root
            .as_deref()
            .ok_or(AnimatorError::NoProject)?;
        let abs = resolve_res_path(root, res_path)
            .ok_or_else(|| AnimatorError::InvalidPath(res_path.to_owned()))?;
        let text = fs::read_to_string(&abs).map_err(|source| AnimatorError::Io {
            path: abs,
            source,
        })?;
        self.open_from_str(res_path, &text)
    }

    /// Opens a `.manim` controller directly from in-memory `mtext` text.
    pub fn open_from_str(&mut self, res_path: &str, text: &str) -> Result<(), AnimatorError> {
        let (controller, warnings) = AnimatorController::parse_str(text)?;
        self.path = res_path.to_owned();
        self.controller = controller;
        self.warnings = warnings;
        self.ensure_layer_defaults();
        self.selected_layer = 0;
        self.selection = AnimatorSelection::default();
        for i in 0..self.controller.layers.len() {
            self.ensure_positions_initialized(i as i32);
        }
        self.dirty = false;
        self.undo.clear();
        self.redo.clear();
        self.edit_open = false;
        self.edit_dirty = false;
        self.last_committed = self.snapshot();
        self.loaded_model_path.clear();
        self.available_clips.clear();
        self.available_nodes.clear();
        self.recompute_warnings();
        self.state_revision += 1;
        Ok(())
    }

    /// Opens a `.manim` controller directly from an [`AnimatorController`].
    pub fn open_controller(&mut self, res_path: impl Into<String>, controller: AnimatorController) {
        self.path = res_path.into();
        self.controller = controller;
        self.warnings.clear();
        self.ensure_layer_defaults();
        self.selected_layer = 0;
        self.selection = AnimatorSelection::default();
        for i in 0..self.controller.layers.len() {
            self.ensure_positions_initialized(i as i32);
        }
        self.dirty = false;
        self.undo.clear();
        self.redo.clear();
        self.edit_open = false;
        self.edit_dirty = false;
        self.last_committed = self.snapshot();
        self.loaded_model_path.clear();
        self.available_clips.clear();
        self.available_nodes.clear();
        self.recompute_warnings();
        self.state_revision += 1;
    }

    pub fn close(&mut self) {
        self.path.clear();
        self.controller = AnimatorController::default();
        self.warnings.clear();
        self.available_clips.clear();
        self.available_nodes.clear();
        self.loaded_model_path.clear();
        self.dirty = false;
        self.selected_layer = 0;
        self.selection = AnimatorSelection::default();
        self.undo.clear();
        self.redo.clear();
        self.edit_open = false;
        self.edit_dirty = false;
        self.state_revision += 1;
    }

    pub fn is_open(&self) -> bool {
        !self.path.is_empty()
    }

    pub fn path(&self) -> &str {
        &self.path
    }

    pub fn is_dirty(&self) -> bool {
        self.dirty
    }

    pub fn state_revision(&self) -> u64 {
        self.state_revision
    }

    pub fn controller(&self) -> &AnimatorController {
        &self.controller
    }

    pub fn warnings(&self) -> &[String] {
        &self.warnings
    }

    pub fn available_clips(&self) -> &[String] {
        &self.available_clips
    }

    pub fn available_nodes(&self) -> &[String] {
        &self.available_nodes
    }

    /// Round-trip validates and atomically writes the `.manim` file to `project_root`.
    pub fn save(&mut self) -> Result<(), AnimatorError> {
        if self.path.is_empty() {
            return Err(AnimatorError::NotOpen);
        }
        let root = self
            .project_root
            .as_deref()
            .ok_or(AnimatorError::NoProject)?;
        let abs = resolve_res_path(root, &self.path)
            .ok_or_else(|| AnimatorError::InvalidPath(self.path.clone()))?;
        self.commit_edit();
        let text = self.controller.save_to_string();
        let (_, warnings) = AnimatorController::parse_str(&text)?;
        self.controller.save(&abs)?;
        self.dirty = false;
        self.warnings = warnings;
        self.recompute_warnings();
        self.state_revision += 1;
        Ok(())
    }

    // ----------------------------------------- Model Introspection Hook ---

    /// Populates `available_clips` and `available_nodes` from an `InspectAsset` JSON
    /// payload for a `Model` asset (matching `mercury/introspection/introspection.cc`).
    ///
    /// Expects `clips` entries as `{ "name": "...", "duration": ... }` (or bare strings)
    /// and `nodes` entries as `{ "name": "...", ... }` (or bare strings).
    pub fn populate_from_inspect_asset_json(
        &mut self,
        inspect_json: &str,
    ) -> Result<(), AnimatorError> {
        let value: JsonValue = serde_json::from_str(inspect_json)?;
        self.populate_from_inspect_asset_value(&value)
    }

    /// Same as [`Self::populate_from_inspect_asset_json`] for an already-parsed JSON value.
    pub fn populate_from_inspect_asset_value(
        &mut self,
        value: &JsonValue,
    ) -> Result<(), AnimatorError> {
        let mut clips = Vec::new();
        if let Some(arr) = value.get("clips").and_then(JsonValue::as_array) {
            for item in arr {
                if let Some(name) = item.as_str() {
                    clips.push(name.to_owned());
                } else if let Some(name) = item.get("name").and_then(JsonValue::as_str) {
                    clips.push(name.to_owned());
                }
            }
        }
        let mut nodes = Vec::new();
        if let Some(arr) = value.get("nodes").and_then(JsonValue::as_array) {
            for item in arr {
                let name = item
                    .as_str()
                    .or_else(|| item.get("name").and_then(JsonValue::as_str));
                if let Some(n) = name
                    && !n.is_empty()
                {
                    nodes.push(n.to_owned());
                }
            }
        }
        let model_path = value
            .get("path")
            .and_then(JsonValue::as_str)
            .map(str::to_owned)
            .unwrap_or_else(|| self.controller.model.clone());
        self.set_available_model_info(model_path, clips, nodes);
        Ok(())
    }

    /// Directly sets the available clip and bone/node names for the currently assigned model.
    pub fn set_available_model_info(
        &mut self,
        model_path: impl Into<String>,
        clips: Vec<String>,
        nodes: Vec<String>,
    ) {
        self.loaded_model_path = model_path.into();
        self.available_clips = clips;
        self.available_nodes = nodes;
        self.recompute_warnings();
        self.state_revision += 1;
    }

    /// Returns `true` when the assigned model path differs from the last inspected model path,
    /// signaling that the caller should run `InspectAsset` and feed it to
    /// [`Self::populate_from_inspect_asset_json`].
    pub fn needs_model_info_refresh(&self) -> bool {
        !self.controller.model.is_empty() && self.controller.model != self.loaded_model_path
    }

    fn invalidate_stale_model_info(&mut self) {
        if self.controller.model != self.loaded_model_path {
            self.loaded_model_path.clear();
            self.available_clips.clear();
            self.available_nodes.clear();
        }
    }

    fn recompute_warnings(&mut self) {
        self.warnings.clear();
        match AnimatorController::parse_str(&self.controller.save_to_string()) {
            Ok((_, mut w)) => self.warnings.append(&mut w),
            Err(e) => self.warnings.push(e.to_string()),
        }
        if !self.available_clips.is_empty() {
            let has_clip = |clip: &str| -> bool {
                if clip.is_empty() {
                    return true;
                }
                for avail in &self.available_clips {
                    if avail == clip {
                        return true;
                    }
                    if let Some((_, suffix)) = avail.rsplit_once('|')
                        && suffix == clip
                    {
                        return true;
                    }
                }
                false
            };
            for layer in &self.controller.layers {
                for state in &layer.states {
                    if state.blend == AnimatorBlend::Clip {
                        if !has_clip(&state.clip) {
                            self.warnings.push(format!(
                                "state \"{}\" references clip \"{}\" not found in model",
                                state.name, state.clip
                            ));
                        }
                    } else {
                        for m in &state.motions {
                            if !has_clip(&m.clip) {
                                self.warnings.push(format!(
                                    "blend state \"{}\" references clip \"{}\" not found in model",
                                    state.name, m.clip
                                ));
                            }
                        }
                    }
                }
            }
        }
    }

    // ----------------------------------------------------------- Undo/Redo ---

    fn snapshot(&self) -> AnimatorSnapshot {
        AnimatorSnapshot {
            controller: self.controller.clone(),
            selected_layer: self.selected_layer,
            selection: self.selection,
        }
    }

    pub fn begin_edit(&mut self) {
        if self.edit_open {
            return;
        }
        self.edit_open = true;
        self.edit_dirty = false;
        self.last_committed = self.snapshot();
    }

    pub fn commit_edit(&mut self) {
        if !self.edit_open {
            return;
        }
        self.edit_open = false;
        if !self.edit_dirty {
            return;
        }
        self.edit_dirty = false;
        if self.controller.save_to_string() == self.last_committed.controller.save_to_string() {
            return;
        }
        self.checkpoint();
    }

    fn checkpoint(&mut self) {
        let prev = std::mem::take(&mut self.last_committed);
        self.undo.push(prev);
        if self.undo.len() > MAX_UNDO_DEPTH {
            self.undo.remove(0);
        }
        self.redo.clear();
        self.last_committed = self.snapshot();
    }

    fn mark_changed(&mut self, coalesced: bool) {
        self.dirty = true;
        if self.edit_open {
            self.edit_dirty = true;
        }
        if !coalesced && !self.edit_open {
            self.checkpoint();
        }
        self.recompute_warnings();
        self.state_revision += 1;
    }

    pub fn can_undo(&self) -> bool {
        !self.undo.is_empty()
    }

    pub fn can_redo(&self) -> bool {
        !self.redo.is_empty()
    }

    fn clamp_selection_after_restore(&mut self) {
        match self.selection.kind {
            AnimatorSelectionKind::State => {
                let valid = self.selected_layer().is_some_and(|l| {
                    self.selection.index >= 0 && (self.selection.index as usize) < l.states.len()
                });
                if !valid {
                    self.selection = AnimatorSelection::default();
                }
            }
            AnimatorSelectionKind::Transition => {
                let valid = self.selected_layer().is_some_and(|l| {
                    self.selection.index >= 0
                        && (self.selection.index as usize) < l.transitions.len()
                });
                if !valid {
                    self.selection = AnimatorSelection::default();
                }
            }
            _ => {}
        }
    }

    pub fn undo(&mut self) {
        self.commit_edit();
        let Some(snap) = self.undo.pop() else {
            return;
        };
        self.redo.push(self.snapshot());
        self.controller = snap.controller;
        self.selected_layer = snap.selected_layer;
        self.selection = snap.selection;
        self.ensure_layer_defaults();
        self.clamp_selection_after_restore();
        self.last_committed = self.snapshot();
        self.dirty = true;
        self.invalidate_stale_model_info();
        self.recompute_warnings();
        self.state_revision += 1;
    }

    pub fn redo(&mut self) {
        self.commit_edit();
        let Some(snap) = self.redo.pop() else {
            return;
        };
        self.undo.push(self.snapshot());
        self.controller = snap.controller;
        self.selected_layer = snap.selected_layer;
        self.selection = snap.selection;
        self.ensure_layer_defaults();
        self.clamp_selection_after_restore();
        self.last_committed = self.snapshot();
        self.dirty = true;
        self.invalidate_stale_model_info();
        self.recompute_warnings();
        self.state_revision += 1;
    }

    // --------------------------------------------------------- Layer/Sel ---

    fn ensure_layer_defaults(&mut self) {
        if self.controller.layers.is_empty() {
            self.controller.layers.push(AnimatorLayer {
                name: "Base".to_owned(),
                weight: 1.0,
                entry_pos: Some(DEFAULT_ENTRY_POS),
                any_state_pos: Some(DEFAULT_ANY_STATE_POS),
                ..AnimatorLayer::default()
            });
        }
        if self.selected_layer < 0 || self.selected_layer as usize >= self.controller.layers.len() {
            self.selected_layer = 0;
        }
    }

    fn layer_mut(&mut self, layer_idx: i32) -> Option<&mut AnimatorLayer> {
        if layer_idx < 0 {
            return None;
        }
        self.controller.layers.get_mut(layer_idx as usize)
    }

    pub fn selected_layer_index(&self) -> i32 {
        self.selected_layer
    }

    pub fn selected_layer(&self) -> Option<&AnimatorLayer> {
        if self.selected_layer < 0 {
            return None;
        }
        self.controller.layers.get(self.selected_layer as usize)
    }

    pub fn select_layer(&mut self, index: i32) {
        if index < 0 || index as usize >= self.controller.layers.len() {
            return;
        }
        if self.selected_layer == index {
            return;
        }
        self.selected_layer = index;
        self.selection = AnimatorSelection::default();
        self.ensure_positions_initialized(self.selected_layer);
        self.state_revision += 1;
    }

    pub fn current_selection(&self) -> AnimatorSelection {
        self.selection
    }

    pub fn select(&mut self, selection: AnimatorSelection) {
        if self.selection == selection {
            return;
        }
        self.selection = selection;
        self.state_revision += 1;
    }

    pub fn select_by_id(&mut self, kind: i32, index: i32) {
        self.select(AnimatorSelection {
            kind: AnimatorSelectionKind::from_id(kind),
            index,
        });
    }

    // --------------------------------------------------- Positions/Layout ---

    fn ensure_positions_initialized(&mut self, layer_idx: i32) {
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let any_missing = layer.entry_pos.is_none()
            || layer.any_state_pos.is_none()
            || layer.states.iter().any(|s| s.editor_pos.is_none());
        if !any_missing {
            return;
        }
        if layer.entry_pos.is_none() {
            layer.entry_pos = Some(DEFAULT_ENTRY_POS);
        }
        if layer.any_state_pos.is_none() {
            layer.any_state_pos = Some(DEFAULT_ANY_STATE_POS);
        }

        let n = layer.states.len();
        let mut depth = vec![-1_i32; n];
        let mut queue = VecDeque::new();
        if n > 0 {
            let start = layer.default_state.clamp(0, (n - 1) as i32) as usize;
            depth[start] = 0;
            queue.push_back(start);
        }
        while let Some(u) = queue.pop_front() {
            for tr in &layer.transitions {
                if tr.from == u as i32 && tr.to >= 0 && (tr.to as usize) < n {
                    let to = tr.to as usize;
                    if depth[to] == -1 {
                        depth[to] = depth[u] + 1;
                        queue.push_back(to);
                    }
                }
            }
        }
        let max_depth = depth.iter().copied().filter(|&d| d >= 0).max().unwrap_or(0);
        for d in &mut depth {
            if *d < 0 {
                *d = max_depth + 1;
            }
        }
        let mut row_in_col = vec![0_i32; (max_depth + 2) as usize];
        for (i, &col) in depth.iter().enumerate() {
            let row = row_in_col[col as usize];
            row_in_col[col as usize] += 1;
            if layer.states[i].editor_pos.is_none() {
                layer.states[i].editor_pos = Some(Vec2::new(
                    300.0 + (col as f32) * 240.0,
                    120.0 + (row as f32) * 120.0,
                ));
            }
        }
    }

    pub fn state_pos(&self, layer_idx: i32, state_idx: i32) -> Vec2 {
        if layer_idx < 0 || state_idx < 0 {
            return Vec2::ZERO;
        }
        let Some(layer) = self.controller.layers.get(layer_idx as usize) else {
            return Vec2::ZERO;
        };
        let Some(state) = layer.states.get(state_idx as usize) else {
            return Vec2::ZERO;
        };
        state
            .editor_pos
            .unwrap_or_else(|| Vec2::new(300.0 + (state_idx as f32) * 240.0, 120.0))
    }

    pub fn entry_pos(&self, layer_idx: i32) -> Vec2 {
        if layer_idx < 0 {
            return DEFAULT_ENTRY_POS;
        }
        self.controller
            .layers
            .get(layer_idx as usize)
            .and_then(|l| l.entry_pos)
            .unwrap_or(DEFAULT_ENTRY_POS)
    }

    pub fn any_state_pos(&self, layer_idx: i32) -> Vec2 {
        if layer_idx < 0 {
            return DEFAULT_ANY_STATE_POS;
        }
        self.controller
            .layers
            .get(layer_idx as usize)
            .and_then(|l| l.any_state_pos)
            .unwrap_or(DEFAULT_ANY_STATE_POS)
    }

    pub fn set_state_pos(&mut self, layer_idx: i32, state_idx: i32, pos: Vec2, coalesced: bool) {
        if !pos.x.is_finite() || !pos.y.is_finite() || state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if state
            .editor_pos
            .is_some_and(|p| p.x == pos.x && p.y == pos.y)
        {
            return;
        }
        state.editor_pos = Some(pos);
        self.mark_changed(coalesced);
    }

    pub fn set_entry_pos(&mut self, layer_idx: i32, pos: Vec2, coalesced: bool) {
        if !pos.x.is_finite() || !pos.y.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        if layer
            .entry_pos
            .is_some_and(|cur| cur.x == pos.x && cur.y == pos.y)
        {
            return;
        }
        layer.entry_pos = Some(pos);
        self.mark_changed(coalesced);
    }

    pub fn set_any_state_pos(&mut self, layer_idx: i32, pos: Vec2, coalesced: bool) {
        if !pos.x.is_finite() || !pos.y.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        if layer
            .any_state_pos
            .is_some_and(|cur| cur.x == pos.x && cur.y == pos.y)
        {
            return;
        }
        layer.any_state_pos = Some(pos);
        self.mark_changed(coalesced);
    }

    pub fn auto_layout(&mut self, layer_idx: i32) {
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        layer.entry_pos = None;
        layer.any_state_pos = None;
        for s in &mut layer.states {
            s.editor_pos = None;
        }
        self.ensure_positions_initialized(layer_idx);
        self.mark_changed(false);
    }

    // ----------------------------------------------------- Model Settings ---

    pub fn set_model(&mut self, model_res_path: &str) {
        if self.controller.model == model_res_path {
            return;
        }
        self.controller.model = model_res_path.to_owned();
        self.invalidate_stale_model_info();
        self.mark_changed(false);
    }

    pub fn set_root_motion_node(&mut self, node_name: &str) {
        if self.controller.root_motion_node == node_name {
            return;
        }
        self.controller.root_motion_node = node_name.to_owned();
        self.mark_changed(false);
    }

    pub fn set_loop_all(&mut self, loop_all: bool) {
        if self.controller.loop_all == loop_all {
            return;
        }
        if loop_all {
            self.controller.set_loop_all(true);
        } else {
            let clips: BTreeSet<String> = self.available_clips.iter().cloned().collect();
            self.controller.set_loop_clips(clips);
        }
        self.mark_changed(false);
    }

    pub fn set_clip_looping(&mut self, clip_name: &str, looping: bool) {
        let mut clips = if self.controller.loop_all {
            self.available_clips.iter().cloned().collect()
        } else {
            self.controller.loop_clips.clone()
        };
        if looping {
            clips.insert(clip_name.to_owned());
        } else {
            clips.remove(clip_name);
        }
        self.controller.set_loop_clips(clips);
        self.mark_changed(false);
    }

    // --------------------------------------------------------- Parameters ---

    fn unique_param_name(&self, base: &str) -> String {
        let exists = |n: &str| self.controller.parameters.iter().any(|p| p.name == n);
        if !exists(base) {
            return base.to_owned();
        }
        for i in 1.. {
            let cand = format!("{base}{i}");
            if !exists(&cand) {
                return cand;
            }
        }
        unreachable!()
    }

    fn find_param(&self, name: &str) -> Option<&AnimatorParameter> {
        self.controller.parameters.iter().find(|p| p.name == name)
    }

    pub fn add_parameter(&mut self, param_type: AnimatorParameterType, name: &str) -> i32 {
        let base = if name.is_empty() {
            match param_type {
                AnimatorParameterType::Float => "NewFloat",
                AnimatorParameterType::Int => "NewInt",
                AnimatorParameterType::Bool => "NewBool",
                AnimatorParameterType::Trigger => "NewTrigger",
            }
        } else {
            name
        };
        let unique = self.unique_param_name(base);
        self.controller.parameters.push(AnimatorParameter {
            name: unique,
            param_type,
            default_value: 0.0,
        });
        let idx = (self.controller.parameters.len() - 1) as i32;
        self.mark_changed(false);
        idx
    }

    pub fn rename_parameter(&mut self, index: i32, new_name: &str) -> bool {
        if index < 0 || index as usize >= self.controller.parameters.len() || new_name.is_empty() {
            return false;
        }
        let idx = index as usize;
        let old_name = self.controller.parameters[idx].name.clone();
        if old_name == new_name {
            return true;
        }
        if self
            .controller
            .parameters
            .iter()
            .enumerate()
            .any(|(i, p)| i != idx && p.name == new_name)
        {
            return false;
        }
        self.controller.parameters[idx].name = new_name.to_owned();
        for layer in &mut self.controller.layers {
            for state in &mut layer.states {
                if state.parameter == old_name {
                    state.parameter = new_name.to_owned();
                }
                if state.parameter_y == old_name {
                    state.parameter_y = new_name.to_owned();
                }
                if state.speed_parameter == old_name {
                    state.speed_parameter = new_name.to_owned();
                }
            }
            for tr in &mut layer.transitions {
                for cond in &mut tr.conditions {
                    if cond.parameter == old_name {
                        cond.parameter = new_name.to_owned();
                    }
                }
            }
        }
        self.mark_changed(false);
        true
    }

    pub fn set_parameter_type(&mut self, index: i32, param_type: AnimatorParameterType) {
        if index < 0 || index as usize >= self.controller.parameters.len() {
            return;
        }
        let p = &mut self.controller.parameters[index as usize];
        if p.param_type == param_type {
            return;
        }
        p.param_type = param_type;
        match param_type {
            AnimatorParameterType::Trigger => p.default_value = 0.0,
            AnimatorParameterType::Bool => {
                p.default_value = if p.default_value != 0.0 { 1.0 } else { 0.0 };
            }
            AnimatorParameterType::Int => p.default_value = p.default_value.round(),
            AnimatorParameterType::Float => {}
        }
        self.mark_changed(false);
    }

    pub fn set_parameter_default(&mut self, index: i32, value: f32, coalesced: bool) {
        if index < 0 || index as usize >= self.controller.parameters.len() || !value.is_finite() {
            return;
        }
        let p = &mut self.controller.parameters[index as usize];
        let normalized = match p.param_type {
            AnimatorParameterType::Trigger => 0.0,
            AnimatorParameterType::Bool => {
                if value != 0.0 {
                    1.0
                } else {
                    0.0
                }
            }
            AnimatorParameterType::Int => value.round(),
            AnimatorParameterType::Float => value,
        };
        if p.default_value == normalized {
            return;
        }
        p.default_value = normalized;
        self.mark_changed(coalesced);
    }

    pub fn move_parameter(&mut self, index: i32, delta: i32) {
        let len = self.controller.parameters.len() as i32;
        if index < 0 || index >= len {
            return;
        }
        let target = index + delta;
        if target < 0 || target >= len || target == index {
            return;
        }
        self.controller
            .parameters
            .swap(index as usize, target as usize);
        self.mark_changed(false);
    }

    pub fn remove_parameter(&mut self, index: i32) {
        if index < 0 || index as usize >= self.controller.parameters.len() {
            return;
        }
        self.controller.parameters.remove(index as usize);
        self.mark_changed(false);
    }

    // ------------------------------------------------------------- Layers ---

    fn unique_layer_name(&self, base: &str) -> String {
        let exists = |n: &str| self.controller.layers.iter().any(|l| l.name == n);
        if !exists(base) {
            return base.to_owned();
        }
        for i in 1.. {
            let cand = format!("{base}{i}");
            if !exists(&cand) {
                return cand;
            }
        }
        unreachable!()
    }

    pub fn add_layer(&mut self, name: &str) -> i32 {
        let base = if name.is_empty() { "Layer" } else { name };
        let unique = self.unique_layer_name(base);
        self.controller.layers.push(AnimatorLayer {
            name: unique,
            weight: 1.0,
            entry_pos: Some(DEFAULT_ENTRY_POS),
            any_state_pos: Some(DEFAULT_ANY_STATE_POS),
            ..AnimatorLayer::default()
        });
        self.selected_layer = (self.controller.layers.len() - 1) as i32;
        self.selection = AnimatorSelection::default();
        self.mark_changed(false);
        self.selected_layer
    }

    pub fn rename_layer(&mut self, index: i32, new_name: &str) -> bool {
        if index < 0 || index as usize >= self.controller.layers.len() || new_name.is_empty() {
            return false;
        }
        let idx = index as usize;
        if self.controller.layers[idx].name == new_name {
            return true;
        }
        if self
            .controller
            .layers
            .iter()
            .enumerate()
            .any(|(i, l)| i != idx && l.name == new_name)
        {
            return false;
        }
        self.controller.layers[idx].name = new_name.to_owned();
        self.mark_changed(false);
        true
    }

    pub fn set_layer_weight(&mut self, index: i32, weight: f32, coalesced: bool) {
        if !weight.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(index) else {
            return;
        };
        layer.weight = weight.clamp(0.0, 1.0);
        self.mark_changed(coalesced);
    }

    pub fn set_layer_additive(&mut self, index: i32, additive: bool) {
        let Some(layer) = self.layer_mut(index) else {
            return;
        };
        if layer.additive == additive {
            return;
        }
        layer.additive = additive;
        self.mark_changed(false);
    }

    pub fn move_layer(&mut self, index: i32, delta: i32) {
        let len = self.controller.layers.len() as i32;
        if index < 0 || index >= len {
            return;
        }
        let target = index + delta;
        if target < 0 || target >= len || target == index {
            return;
        }
        self.controller
            .layers
            .swap(index as usize, target as usize);
        if self.selected_layer == index {
            self.selected_layer = target;
        } else if self.selected_layer == target {
            self.selected_layer = index;
        }
        self.mark_changed(false);
    }

    pub fn remove_layer(&mut self, index: i32) {
        if self.controller.layers.len() <= 1
            || index < 0
            || index as usize >= self.controller.layers.len()
        {
            return;
        }
        self.controller.layers.remove(index as usize);
        if self.selected_layer as usize >= self.controller.layers.len() {
            self.selected_layer = (self.controller.layers.len() - 1) as i32;
        }
        self.selection = AnimatorSelection::default();
        self.mark_changed(false);
    }

    // ------------------------------------------------------------- States ---

    fn unique_state_name(&self, layer_idx: i32, base: &str) -> String {
        if layer_idx < 0 {
            return base.to_owned();
        }
        let Some(layer) = self.controller.layers.get(layer_idx as usize) else {
            return base.to_owned();
        };
        let exists = |n: &str| layer.states.iter().any(|s| s.name == n);
        if !exists(base) {
            return base.to_owned();
        }
        for i in 1.. {
            let cand = format!("{base} {i}");
            if !exists(&cand) {
                return cand;
            }
        }
        unreachable!()
    }

    pub fn add_state(
        &mut self,
        layer_idx: i32,
        name: &str,
        pos: Vec2,
        blend: AnimatorBlend,
    ) -> i32 {
        if layer_idx < 0 || layer_idx as usize >= self.controller.layers.len() {
            return -1;
        }
        let base = if name.is_empty() {
            if blend == AnimatorBlend::Clip {
                "New State"
            } else {
                "Blend Tree"
            }
        } else {
            name
        };
        let unique = self.unique_state_name(layer_idx, base);
        let mut state = AnimatorState {
            name: unique,
            blend,
            editor_pos: Some(pos),
            ..AnimatorState::default()
        };
        if blend == AnimatorBlend::Clip {
            if let Some(first_clip) = self.available_clips.first() {
                state.clip = first_clip.clone();
            }
        } else {
            for p in &self.controller.parameters {
                if p.param_type == AnimatorParameterType::Float {
                    if state.parameter.is_empty() {
                        state.parameter = p.name.clone();
                    } else if state.parameter_y.is_empty() && blend != AnimatorBlend::OneD {
                        state.parameter_y = p.name.clone();
                    }
                }
            }
        }
        let layer = &mut self.controller.layers[layer_idx as usize];
        let first = layer.states.is_empty();
        layer.states.push(state);
        let idx = (layer.states.len() - 1) as i32;
        if first {
            layer.default_state = 0;
        }
        self.selection = AnimatorSelection {
            kind: AnimatorSelectionKind::State,
            index: idx,
        };
        self.mark_changed(false);
        idx
    }

    pub fn duplicate_state(&mut self, layer_idx: i32, state_idx: i32) -> i32 {
        if layer_idx < 0 || state_idx < 0 {
            return -1;
        }
        let Some(layer) = self.controller.layers.get(layer_idx as usize) else {
            return -1;
        };
        let Some(orig) = layer.states.get(state_idx as usize) else {
            return -1;
        };
        let mut copy = orig.clone();
        let orig_name = copy.name.clone();
        copy.name = self.unique_state_name(layer_idx, &orig_name);
        copy.editor_pos = Some(self.state_pos(layer_idx, state_idx) + Vec2::new(40.0, 40.0));
        let layer = &mut self.controller.layers[layer_idx as usize];
        layer.states.push(copy);
        let idx = (layer.states.len() - 1) as i32;
        self.selection = AnimatorSelection {
            kind: AnimatorSelectionKind::State,
            index: idx,
        };
        self.mark_changed(false);
        idx
    }

    pub fn rename_state(&mut self, layer_idx: i32, state_idx: i32, new_name: &str) -> bool {
        if state_idx < 0 || new_name.is_empty() || new_name == "Any State" {
            return false;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return false;
        };
        let sidx = state_idx as usize;
        if sidx >= layer.states.len() {
            return false;
        }
        if layer.states[sidx].name == new_name {
            return true;
        }
        if layer
            .states
            .iter()
            .enumerate()
            .any(|(i, s)| i != sidx && s.name == new_name)
        {
            return false;
        }
        layer.states[sidx].name = new_name.to_owned();
        self.mark_changed(false);
        true
    }

    pub fn set_default_state(&mut self, layer_idx: i32, state_idx: i32) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        if state_idx as usize >= layer.states.len() || layer.default_state == state_idx {
            return;
        }
        layer.default_state = state_idx;
        self.mark_changed(false);
    }

    pub fn remove_state(&mut self, layer_idx: i32, state_idx: i32) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        if state_idx as usize >= layer.states.len() {
            return;
        }
        layer.states.remove(state_idx as usize);
        layer
            .transitions
            .retain(|tr| tr.from != state_idx && tr.to != state_idx);
        for tr in &mut layer.transitions {
            if tr.from > state_idx {
                tr.from -= 1;
            }
            if tr.to > state_idx {
                tr.to -= 1;
            }
        }
        if layer.default_state == state_idx {
            layer.default_state = 0;
        } else if layer.default_state > state_idx {
            layer.default_state -= 1;
        }
        if layer.states.is_empty() {
            layer.default_state = 0;
        } else {
            layer.default_state = layer.default_state.clamp(0, (layer.states.len() - 1) as i32);
        }
        match self.selection.kind {
            AnimatorSelectionKind::State if self.selection.index == state_idx => {
                self.selection = AnimatorSelection::default();
            }
            AnimatorSelectionKind::State if self.selection.index > state_idx => {
                self.selection.index -= 1;
            }
            AnimatorSelectionKind::Transition => {
                self.selection = AnimatorSelection::default();
            }
            _ => {}
        }
        self.mark_changed(false);
    }

    pub fn set_state_speed(&mut self, layer_idx: i32, state_idx: i32, speed: f32, coalesced: bool) {
        if state_idx < 0 || !speed.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        state.speed = speed;
        self.mark_changed(coalesced);
    }

    pub fn set_state_speed_parameter(&mut self, layer_idx: i32, state_idx: i32, param: &str) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if state.speed_parameter == param {
            return;
        }
        state.speed_parameter = param.to_owned();
        self.mark_changed(false);
    }

    pub fn set_state_clip(&mut self, layer_idx: i32, state_idx: i32, clip: &str) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if state.clip == clip {
            return;
        }
        state.clip = clip.to_owned();
        self.mark_changed(false);
    }

    pub fn set_state_blend(&mut self, layer_idx: i32, state_idx: i32, blend: AnimatorBlend) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(st) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if st.blend == blend {
            return;
        }
        st.blend = blend;
        if blend != AnimatorBlend::Clip && st.motions.is_empty() && !st.clip.is_empty() {
            st.motions.push(BlendMotion {
                clip: st.clip.clone(),
                ..BlendMotion::default()
            });
        }
        self.mark_changed(false);
    }

    pub fn set_state_parameter(&mut self, layer_idx: i32, state_idx: i32, param: &str) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if state.parameter == param {
            return;
        }
        state.parameter = param.to_owned();
        self.mark_changed(false);
    }

    pub fn set_state_parameter_y(&mut self, layer_idx: i32, state_idx: i32, param: &str) {
        if state_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if state.parameter_y == param {
            return;
        }
        state.parameter_y = param.to_owned();
        self.mark_changed(false);
    }

    // ------------------------------------------------- Blend Tree Motions ---

    pub fn add_blend_motion(&mut self, layer_idx: i32, state_idx: i32, clip: &str) -> i32 {
        if layer_idx < 0 || state_idx < 0 {
            return -1;
        }
        let fallback_clip = if clip.is_empty() {
            self.available_clips.first().cloned().unwrap_or_default()
        } else {
            clip.to_owned()
        };
        let Some(layer) = self.layer_mut(layer_idx) else {
            return -1;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return -1;
        };
        let threshold = state
            .motions
            .last()
            .map(|m| m.threshold + 1.0)
            .unwrap_or(0.0);
        state.motions.push(BlendMotion {
            clip: fallback_clip,
            threshold,
            position: Vec2::ZERO,
            time_scale: 1.0,
        });
        let idx = (state.motions.len() - 1) as i32;
        self.mark_changed(false);
        idx
    }

    pub fn remove_blend_motion(&mut self, layer_idx: i32, state_idx: i32, motion_idx: i32) {
        if state_idx < 0 || motion_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        if motion_idx as usize >= state.motions.len() {
            return;
        }
        state.motions.remove(motion_idx as usize);
        self.mark_changed(false);
    }

    pub fn set_blend_motion_clip(
        &mut self,
        layer_idx: i32,
        state_idx: i32,
        motion_idx: i32,
        clip: &str,
    ) {
        if state_idx < 0 || motion_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        let Some(motion) = state.motions.get_mut(motion_idx as usize) else {
            return;
        };
        if motion.clip == clip {
            return;
        }
        motion.clip = clip.to_owned();
        self.mark_changed(false);
    }

    pub fn set_blend_motion_threshold(
        &mut self,
        layer_idx: i32,
        state_idx: i32,
        motion_idx: i32,
        threshold: f32,
        coalesced: bool,
    ) {
        if state_idx < 0 || motion_idx < 0 || !threshold.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        let Some(motion) = state.motions.get_mut(motion_idx as usize) else {
            return;
        };
        motion.threshold = threshold;
        self.mark_changed(coalesced);
    }

    pub fn set_blend_motion_position(
        &mut self,
        layer_idx: i32,
        state_idx: i32,
        motion_idx: i32,
        position: Vec2,
        coalesced: bool,
    ) {
        if state_idx < 0 || motion_idx < 0 || !position.x.is_finite() || !position.y.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        let Some(motion) = state.motions.get_mut(motion_idx as usize) else {
            return;
        };
        motion.position = position;
        self.mark_changed(coalesced);
    }

    pub fn set_blend_motion_time_scale(
        &mut self,
        layer_idx: i32,
        state_idx: i32,
        motion_idx: i32,
        time_scale: f32,
        coalesced: bool,
    ) {
        if state_idx < 0 || motion_idx < 0 || !time_scale.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(state) = layer.states.get_mut(state_idx as usize) else {
            return;
        };
        let Some(motion) = state.motions.get_mut(motion_idx as usize) else {
            return;
        };
        motion.time_scale = time_scale;
        self.mark_changed(coalesced);
    }

    // -------------------------------------------------------- Transitions ---

    /// Adds a transition from `from` (`-1` for `Any State`) to `to`.
    pub fn add_transition(&mut self, layer_idx: i32, from: i32, to: i32) -> i32 {
        let params_empty = self.controller.parameters.is_empty();
        let Some(layer) = self.layer_mut(layer_idx) else {
            return -1;
        };
        let n = layer.states.len() as i32;
        if to < 0 || to >= n || from < -1 || from >= n {
            return -1;
        }
        let tr = AnimatorTransition {
            from,
            to,
            duration: 0.25,
            fixed_duration: true,
            offset: 0.0,
            has_exit_time: from >= 0 && params_empty,
            exit_time: 0.9,
            conditions: Vec::new(),
        };
        layer.transitions.push(tr);
        let idx = (layer.transitions.len() - 1) as i32;
        self.selection = AnimatorSelection {
            kind: AnimatorSelectionKind::Transition,
            index: idx,
        };
        self.mark_changed(false);
        idx
    }

    pub fn remove_transition(&mut self, layer_idx: i32, trans_idx: i32) {
        if trans_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        if trans_idx as usize >= layer.transitions.len() {
            return;
        }
        layer.transitions.remove(trans_idx as usize);
        if self.selection.kind == AnimatorSelectionKind::Transition {
            if self.selection.index == trans_idx {
                self.selection = AnimatorSelection::default();
            } else if self.selection.index > trans_idx {
                self.selection.index -= 1;
            }
        }
        self.mark_changed(false);
    }

    pub fn move_transition(&mut self, layer_idx: i32, trans_idx: i32, delta: i32) {
        if trans_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let len = layer.transitions.len() as i32;
        if trans_idx >= len {
            return;
        }
        let target = trans_idx + delta;
        if target < 0 || target >= len {
            return;
        }
        layer.transitions.swap(trans_idx as usize, target as usize);
        if self.selection.kind == AnimatorSelectionKind::Transition
            && self.selection.index == trans_idx
        {
            self.selection.index = target;
        }
        self.mark_changed(false);
    }

    pub fn set_transition_duration(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        duration: f32,
        coalesced: bool,
    ) {
        if trans_idx < 0 || !duration.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        tr.duration = duration.max(0.0);
        self.mark_changed(coalesced);
    }

    pub fn set_transition_fixed_duration(&mut self, layer_idx: i32, trans_idx: i32, fixed: bool) {
        if trans_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        if tr.fixed_duration == fixed {
            return;
        }
        tr.fixed_duration = fixed;
        self.mark_changed(false);
    }

    pub fn set_transition_offset(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        offset: f32,
        coalesced: bool,
    ) {
        if trans_idx < 0 || !offset.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        tr.offset = offset.clamp(0.0, 1.0);
        self.mark_changed(coalesced);
    }

    pub fn set_transition_has_exit_time(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        has_exit_time: bool,
    ) {
        if trans_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        if tr.has_exit_time == has_exit_time {
            return;
        }
        tr.has_exit_time = has_exit_time;
        self.mark_changed(false);
    }

    pub fn set_transition_exit_time(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        exit_time: f32,
        coalesced: bool,
    ) {
        if trans_idx < 0 || !exit_time.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        tr.exit_time = exit_time.max(0.0);
        self.mark_changed(coalesced);
    }

    /// Atomic combined edit matching `me_anim_set_transition_exit_time`.
    pub fn set_transition_exit_time_combined(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        has_exit_time: bool,
        exit_time: f32,
    ) {
        self.begin_edit();
        self.set_transition_has_exit_time(layer_idx, trans_idx, has_exit_time);
        self.set_transition_exit_time(layer_idx, trans_idx, exit_time, true);
        self.commit_edit();
    }

    pub fn add_condition(&mut self, layer_idx: i32, trans_idx: i32) -> i32 {
        if layer_idx < 0 || trans_idx < 0 {
            return -1;
        }
        let default_cond = if let Some(first) = self.controller.parameters.first() {
            AnimatorCondition {
                parameter: first.name.clone(),
                mode: AnimatorConditionMode::default_for_param(Some(first)),
                threshold: 0.0,
            }
        } else {
            AnimatorCondition::default()
        };
        let Some(layer) = self.layer_mut(layer_idx) else {
            return -1;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return -1;
        };
        tr.conditions.push(default_cond);
        let idx = (tr.conditions.len() - 1) as i32;
        self.mark_changed(false);
        idx
    }

    pub fn remove_condition(&mut self, layer_idx: i32, trans_idx: i32, cond_idx: i32) {
        if trans_idx < 0 || cond_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        if cond_idx as usize >= tr.conditions.len() {
            return;
        }
        tr.conditions.remove(cond_idx as usize);
        self.mark_changed(false);
    }

    pub fn set_condition_parameter(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        cond_idx: i32,
        param: &str,
    ) {
        if trans_idx < 0 || cond_idx < 0 {
            return;
        }
        let default_mode = AnimatorConditionMode::default_for_param(self.find_param(param));
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        let Some(cond) = tr.conditions.get_mut(cond_idx as usize) else {
            return;
        };
        cond.parameter = param.to_owned();
        cond.mode = default_mode;
        self.mark_changed(false);
    }

    pub fn set_condition_mode(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        cond_idx: i32,
        mode: AnimatorConditionMode,
    ) {
        if trans_idx < 0 || cond_idx < 0 {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        let Some(cond) = tr.conditions.get_mut(cond_idx as usize) else {
            return;
        };
        if cond.mode == mode {
            return;
        }
        cond.mode = mode;
        self.mark_changed(false);
    }

    pub fn set_condition_threshold(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        cond_idx: i32,
        threshold: f32,
        coalesced: bool,
    ) {
        if trans_idx < 0 || cond_idx < 0 || !threshold.is_finite() {
            return;
        }
        let Some(layer) = self.layer_mut(layer_idx) else {
            return;
        };
        let Some(tr) = layer.transitions.get_mut(trans_idx as usize) else {
            return;
        };
        let Some(cond) = tr.conditions.get_mut(cond_idx as usize) else {
            return;
        };
        cond.threshold = threshold;
        self.mark_changed(coalesced);
    }

    /// Atomic combined edit matching `me_anim_set_condition`.
    pub fn set_condition(
        &mut self,
        layer_idx: i32,
        trans_idx: i32,
        cond_idx: i32,
        param: &str,
        mode: AnimatorConditionMode,
        threshold: f32,
    ) {
        if layer_idx < 0 || trans_idx < 0 || cond_idx < 0 {
            return;
        }
        let Some(layer) = self.controller.layers.get(layer_idx as usize) else {
            return;
        };
        let Some(tr) = layer.transitions.get(trans_idx as usize) else {
            return;
        };
        let Some(existing) = tr.conditions.get(cond_idx as usize) else {
            return;
        };
        let param_changed = existing.parameter != param;
        self.begin_edit();
        if param_changed {
            self.set_condition_parameter(layer_idx, trans_idx, cond_idx, param);
            let keep_mode = self
                .find_param(param)
                .is_some_and(|p| AnimatorConditionMode::is_valid_for_param(p.param_type, mode));
            if keep_mode {
                self.set_condition_mode(layer_idx, trans_idx, cond_idx, mode);
            }
        } else {
            self.set_condition_mode(layer_idx, trans_idx, cond_idx, mode);
        }
        self.set_condition_threshold(layer_idx, trans_idx, cond_idx, threshold, true);
        self.commit_edit();
    }

    pub fn delete_selected(&mut self) {
        match self.selection.kind {
            AnimatorSelectionKind::State => {
                self.remove_state(self.selected_layer, self.selection.index);
            }
            AnimatorSelectionKind::Transition => {
                self.remove_transition(self.selected_layer, self.selection.index);
            }
            AnimatorSelectionKind::None
            | AnimatorSelectionKind::Entry
            | AnimatorSelectionKind::AnyState => {}
        }
    }

    pub fn duplicate_selected(&mut self) {
        if self.selection.kind == AnimatorSelectionKind::State {
            self.duplicate_state(self.selected_layer, self.selection.index);
        }
    }

    // --------------------------------------------------- UI JSON Snapshot ---

    /// Produces the exact JSON snapshot expected by `mercury-editor` (`me_anim_get_state_json`
    /// / `AnimatorState`).
    pub fn to_state_json(&self, files: &[String], models: &[String]) -> JsonValue {
        if !self.is_open() {
            return json!({
                "open": false,
                "files": files,
                "models": models,
            });
        }

        let params: Vec<JsonValue> = self
            .controller
            .parameters
            .iter()
            .enumerate()
            .map(|(i, p)| {
                json!({
                    "index": i,
                    "name": p.name,
                    "type": p.param_type.label(),
                    "default": p.default_value,
                })
            })
            .collect();

        let layers: Vec<JsonValue> = self
            .controller
            .layers
            .iter()
            .enumerate()
            .map(|(i, l)| {
                json!({
                    "index": i,
                    "name": l.name,
                    "weight": l.weight,
                    "additive": l.additive,
                    "default_state": l.default_state,
                    "state_count": l.states.len(),
                })
            })
            .collect();

        let li = self.selected_layer;
        let entry = self.entry_pos(li);
        let any_state = self.any_state_pos(li);
        let mut states = Vec::new();
        let mut transitions = Vec::new();
        let mut default_state = 0;

        if let Some(layer) = self.selected_layer() {
            default_state = layer.default_state;
            for (i, st) in layer.states.iter().enumerate() {
                let pos = self.state_pos(li, i as i32);
                let motions: Vec<JsonValue> = st
                    .motions
                    .iter()
                    .map(|m| {
                        json!({
                            "clip": m.clip,
                            "threshold": m.threshold,
                            "position": [m.position.x, m.position.y],
                            "time_scale": m.time_scale,
                        })
                    })
                    .collect();
                states.push(json!({
                    "index": i,
                    "name": st.name,
                    "clip": st.clip,
                    "speed": st.speed,
                    "speed_parameter": st.speed_parameter,
                    "blend": st.blend.label(),
                    "parameter": st.parameter,
                    "parameter_y": st.parameter_y,
                    "motions": motions,
                    "is_default": i as i32 == layer.default_state,
                    "x": pos.x,
                    "y": pos.y,
                }));
            }
            for (i, tr) in layer.transitions.iter().enumerate() {
                let conds: Vec<JsonValue> = tr
                    .conditions
                    .iter()
                    .enumerate()
                    .map(|(ci, cd)| {
                        json!({
                            "index": ci,
                            "parameter": cd.parameter,
                            "mode": cd.mode.label(),
                            "threshold": cd.threshold,
                        })
                    })
                    .collect();
                transitions.push(json!({
                    "index": i,
                    "from": tr.from,
                    "to": tr.to,
                    "duration": tr.duration,
                    "fixed_duration": tr.fixed_duration,
                    "offset": tr.offset,
                    "has_exit_time": tr.has_exit_time,
                    "exit_time": tr.exit_time,
                    "conditions": conds,
                }));
            }
        }

        let loop_clips: Vec<&str> = self
            .controller
            .loop_clips
            .iter()
            .map(String::as_str)
            .collect();

        json!({
            "open": true,
            "path": self.path,
            "dirty": self.dirty,
            "can_undo": self.can_undo(),
            "can_redo": self.can_redo(),
            "model": self.controller.model,
            "root_motion_node": self.controller.root_motion_node,
            "loop_all": self.controller.loop_all,
            "loop_clips": loop_clips,
            "available_clips": self.available_clips,
            "available_nodes": self.available_nodes,
            "warnings": self.warnings,
            "parameters": params,
            "layers": layers,
            "selected_layer": li,
            "default_state": default_state,
            "entry_pos": [entry.x, entry.y],
            "any_state_pos": [any_state.x, any_state.y],
            "states": states,
            "transitions": transitions,
            "selection": {
                "kind": self.selection.kind.as_str(),
                "index": self.selection.index,
            },
            "files": files,
            "models": models,
        })
    }

    /// Applies an atomic batch of `inspect_or_edit_animator` RPC ops to this in-memory
    /// document, pushing one undo checkpoint on success.
    pub fn apply_rpc_ops(&mut self, ops: &[JsonValue]) -> AnimatorRpcResponse {
        let mut working = self.controller.clone();
        if let Err(err) = apply_animator_rpc_ops(&mut working, ops) {
            return AnimatorRpcResponse::error(err);
        }
        let serialized = working.save_to_string();
        let (_, warnings) = match AnimatorController::parse_str(&serialized) {
            Ok(res) => res,
            Err(e) => {
                return AnimatorRpcResponse::error(format!(
                    "generated .manim failed validation: {e}"
                ));
            }
        };
        if !ops.is_empty() {
            self.begin_edit();
            self.controller = working;
            self.ensure_layer_defaults();
            for i in 0..self.controller.layers.len() {
                self.ensure_positions_initialized(i as i32);
            }
            self.clamp_selection_after_restore();
            self.invalidate_stale_model_info();
            self.mark_changed(true);
            self.commit_edit();
        }
        AnimatorRpcResponse::ok(animator_to_rpc_json(&self.controller, &self.path, &warnings))
    }
}

// ----------------------------------------- inspect_or_edit_animator RPC ---

/// Result of an `inspect_or_edit_animator` RPC call.
#[derive(Debug, Clone, PartialEq)]
pub struct AnimatorRpcResponse {
    pub ok: bool,
    pub result: JsonValue,
}

impl AnimatorRpcResponse {
    fn ok(result: JsonValue) -> Self {
        Self { ok: true, result }
    }

    fn error(message: impl Into<String>) -> Self {
        Self {
            ok: false,
            result: json!({ "error": message.into() }),
        }
    }
}

fn normalize_res_path(path: &str) -> String {
    let p = path.replace('\\', "/");
    if p.starts_with("res://") {
        p
    } else {
        format!("res://{}", p.trim_start_matches('/'))
    }
}

/// Converts an [`AnimatorController`] into the JSON structure returned by
/// `inspect_or_edit_animator` (`AnimatorToJson` in `editor/rpc/tools/authoring_m5.cc`).
pub fn animator_to_rpc_json(
    ctrl: &AnimatorController,
    res_path: &str,
    warnings: &[String],
) -> JsonValue {
    let params: Vec<JsonValue> = ctrl
        .parameters
        .iter()
        .map(|p| {
            let mut pj = json!({
                "name": p.name,
                "type": p.param_type.as_mtext_str(),
            });
            match p.param_type {
                AnimatorParameterType::Bool => {
                    pj["default"] = JsonValue::Bool(p.default_value != 0.0);
                }
                AnimatorParameterType::Int => {
                    pj["default"] = json!(p.default_value as i32);
                }
                AnimatorParameterType::Float => {
                    pj["default"] = json!(p.default_value);
                }
                AnimatorParameterType::Trigger => {}
            }
            pj
        })
        .collect();

    let layers: Vec<JsonValue> = ctrl
        .layers
        .iter()
        .map(|layer| {
            let states: Vec<JsonValue> = layer
                .states
                .iter()
                .enumerate()
                .map(|(i, st)| {
                    let mut sj = json!({
                        "name": st.name,
                        "speed": st.speed,
                        "default": i as i32 == layer.default_state,
                        "blend": st.blend.as_rpc_str(),
                        "clip": st.clip,
                    });
                    if !st.speed_parameter.is_empty() {
                        sj["speed_parameter"] = JsonValue::String(st.speed_parameter.clone());
                    }
                    if !st.parameter.is_empty() {
                        sj["parameter"] = JsonValue::String(st.parameter.clone());
                    }
                    if !st.parameter_y.is_empty() {
                        sj["parameter_y"] = JsonValue::String(st.parameter_y.clone());
                    }
                    if !st.motions.is_empty() {
                        let motions: Vec<JsonValue> = st
                            .motions
                            .iter()
                            .map(|m| {
                                json!({
                                    "clip": m.clip,
                                    "threshold": m.threshold,
                                    "position": [m.position.x, m.position.y],
                                    "time_scale": m.time_scale,
                                })
                            })
                            .collect();
                        sj["motions"] = JsonValue::Array(motions);
                    }
                    sj
                })
                .collect();

            let transitions: Vec<JsonValue> = layer
                .transitions
                .iter()
                .map(|tr| {
                    let from_name = if tr.from < 0 {
                        "Any State".to_owned()
                    } else {
                        layer
                            .states
                            .get(tr.from as usize)
                            .map(|s| s.name.clone())
                            .unwrap_or_default()
                    };
                    let to_name = if tr.to >= 0 {
                        layer
                            .states
                            .get(tr.to as usize)
                            .map(|s| s.name.clone())
                            .unwrap_or_default()
                    } else {
                        String::new()
                    };
                    let conds: Vec<JsonValue> = tr
                        .conditions
                        .iter()
                        .map(|c| {
                            json!({
                                "parameter": c.parameter,
                                "mode": c.mode.as_mtext_str(),
                                "threshold": c.threshold,
                            })
                        })
                        .collect();
                    json!({
                        "from": from_name,
                        "to": to_name,
                        "duration": tr.duration,
                        "fixed_duration": tr.fixed_duration,
                        "offset": tr.offset,
                        "has_exit_time": tr.has_exit_time,
                        "exit_time": tr.exit_time,
                        "conditions": conds,
                    })
                })
                .collect();

            json!({
                "name": layer.name,
                "weight": layer.weight,
                "blending": if layer.additive { "additive" } else { "override" },
                "states": states,
                "transitions": transitions,
            })
        })
        .collect();

    let loop_clips: Vec<&str> = ctrl.loop_clips.iter().map(String::as_str).collect();

    json!({
        "path": res_path,
        "model": ctrl.model,
        "loop_all": ctrl.loop_all,
        "loop_clips": loop_clips,
        "root_motion_node": ctrl.root_motion_node,
        "parameters": params,
        "layers": layers,
        "warnings": warnings,
    })
}

fn find_layer_idx(ctrl: &AnimatorController, name: &str) -> Option<usize> {
    let lname = if name.is_empty() { "Base" } else { name };
    ctrl.layers.iter().position(|l| l.name == lname)
}

fn find_state_idx(layer: &AnimatorLayer, name: &str) -> Option<usize> {
    layer.states.iter().position(|s| s.name == name)
}

fn apply_animator_rpc_ops(
    ctrl: &mut AnimatorController,
    ops: &[JsonValue],
) -> Result<(), String> {
    for (idx, op_val) in ops.iter().enumerate() {
        let Some(op_obj) = op_val.as_object() else {
            return Err(format!("ops[{idx}] must be an object with string 'op'"));
        };
        let Some(op) = op_obj.get("op").and_then(JsonValue::as_str) else {
            return Err(format!("ops[{idx}] must be an object with string 'op'"));
        };

        match op {
            "set_model" => {
                if let Some(m) = op_obj.get("model").and_then(JsonValue::as_str) {
                    ctrl.model = m.to_owned();
                }
                if let Some(rm) = op_obj.get("root_motion_node").and_then(JsonValue::as_str) {
                    ctrl.root_motion_node = rm.to_owned();
                }
                if let Some(la) = op_obj.get("loop_all").and_then(JsonValue::as_bool) {
                    ctrl.set_loop_all(la);
                }
                if let Some(arr) = op_obj.get("loop_clips").and_then(JsonValue::as_array) {
                    let clips: BTreeSet<String> = arr
                        .iter()
                        .filter_map(|v| v.as_str().map(str::to_owned))
                        .collect();
                    ctrl.set_loop_clips(clips);
                }
            }
            "set_parameter" | "add_parameter" => {
                let Some(name) = op_obj.get("name").and_then(JsonValue::as_str) else {
                    return Err(format!("ops[{idx}] ({op}) requires string 'name'"));
                };
                let mut ptype = AnimatorParameterType::Float;
                if let Some(ts) = op_obj.get("type").and_then(JsonValue::as_str) {
                    ptype = AnimatorParameterType::from_mtext_str(ts).ok_or_else(|| {
                        format!(
                            "ops[{idx}]: unknown parameter type '{ts}' \
                             (expected float, int, bool, trigger)"
                        )
                    })?;
                }
                let mut def_val = 0.0_f32;
                if let Some(dv) = op_obj.get("default") {
                    if let Some(b) = dv.as_bool() {
                        def_val = if b { 1.0 } else { 0.0 };
                    } else if let Some(n) = dv.as_f64() {
                        def_val = n as f32;
                    }
                }
                if let Some(existing) = ctrl.parameters.iter_mut().find(|p| p.name == name) {
                    existing.param_type = ptype;
                    existing.default_value = def_val;
                } else {
                    ctrl.parameters.push(AnimatorParameter {
                        name: name.to_owned(),
                        param_type: ptype,
                        default_value: def_val,
                    });
                }
            }
            "remove_parameter" => {
                let Some(name) = op_obj.get("name").and_then(JsonValue::as_str) else {
                    return Err(format!("ops[{idx}] requires string 'name'"));
                };
                ctrl.parameters.retain(|p| p.name != name);
            }
            "set_layer" | "add_layer" => {
                let Some(name) = op_obj.get("name").and_then(JsonValue::as_str) else {
                    return Err(format!("ops[{idx}] requires string 'name'"));
                };
                let li = if let Some(existing) = find_layer_idx(ctrl, name) {
                    existing
                } else {
                    ctrl.layers.push(AnimatorLayer {
                        name: name.to_owned(),
                        ..AnimatorLayer::default()
                    });
                    ctrl.layers.len() - 1
                };
                let layer = &mut ctrl.layers[li];
                if let Some(w) = op_obj.get("weight").and_then(JsonValue::as_f64) {
                    layer.weight = w as f32;
                }
                if let Some(b) = op_obj.get("blending").and_then(JsonValue::as_str) {
                    layer.additive = b == "additive";
                }
            }
            "remove_layer" => {
                let Some(name) = op_obj.get("name").and_then(JsonValue::as_str) else {
                    return Err(format!("ops[{idx}] requires string 'name'"));
                };
                ctrl.layers.retain(|l| l.name != name);
            }
            "set_state" | "add_state" => {
                let lname = op_obj
                    .get("layer")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("Base");
                let li = if let Some(existing) = find_layer_idx(ctrl, lname) {
                    existing
                } else {
                    ctrl.layers.push(AnimatorLayer {
                        name: lname.to_owned(),
                        ..AnimatorLayer::default()
                    });
                    ctrl.layers.len() - 1
                };
                let Some(sname) = op_obj.get("name").and_then(JsonValue::as_str) else {
                    return Err(format!("ops[{idx}] requires string 'name'"));
                };
                let layer = &mut ctrl.layers[li];
                let sidx = if let Some(existing) = find_state_idx(layer, sname) {
                    existing
                } else {
                    layer.states.push(AnimatorState {
                        name: sname.to_owned(),
                        ..AnimatorState::default()
                    });
                    layer.states.len() - 1
                };
                let st = &mut layer.states[sidx];
                if let Some(c) = op_obj.get("clip").and_then(JsonValue::as_str) {
                    st.clip = c.to_owned();
                }
                if let Some(sp) = op_obj.get("speed").and_then(JsonValue::as_f64) {
                    st.speed = sp as f32;
                }
                if let Some(sp) = op_obj.get("speed_parameter").and_then(JsonValue::as_str) {
                    st.speed_parameter = sp.to_owned();
                }
                if let Some(b) = op_obj.get("blend").and_then(JsonValue::as_str) {
                    st.blend = AnimatorBlend::from_rpc_str(b).ok_or_else(|| {
                        format!(
                            "ops[{idx}]: unknown blend mode '{b}' (expected clip, 1d, \
                             2d_simple, 2d_freeform, 2d_cartesian)"
                        )
                    })?;
                }
                if let Some(p) = op_obj.get("parameter").and_then(JsonValue::as_str) {
                    st.parameter = p.to_owned();
                }
                if let Some(py) = op_obj.get("parameter_y").and_then(JsonValue::as_str) {
                    st.parameter_y = py.to_owned();
                }
                if let Some(arr) = op_obj.get("motions").and_then(JsonValue::as_array) {
                    st.motions.clear();
                    for m in arr {
                        let Some(mobj) = m.as_object() else {
                            continue;
                        };
                        let mut bm = BlendMotion::default();
                        if let Some(c) = mobj.get("clip").and_then(JsonValue::as_str) {
                            bm.clip = c.to_owned();
                        }
                        if let Some(t) = mobj.get("threshold").and_then(JsonValue::as_f64) {
                            bm.threshold = t as f32;
                        }
                        if let Some(pos) = mobj.get("position").and_then(JsonValue::as_array)
                            && pos.len() == 2
                            && let (Some(x), Some(y)) = (pos[0].as_f64(), pos[1].as_f64())
                        {
                            bm.position = Vec2::new(x as f32, y as f32);
                        }
                        if let Some(ts) = mobj.get("time_scale").and_then(JsonValue::as_f64) {
                            bm.time_scale = ts as f32;
                        }
                        st.motions.push(bm);
                    }
                }
                if op_obj.get("default").and_then(JsonValue::as_bool) == Some(true) {
                    layer.default_state = sidx as i32;
                }
            }
            "remove_state" => {
                let lname = op_obj
                    .get("layer")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("Base");
                let Some(li) = find_layer_idx(ctrl, lname) else {
                    return Err(format!("layer '{lname}' not found"));
                };
                let Some(sname) = op_obj.get("name").and_then(JsonValue::as_str) else {
                    return Err(format!("ops[{idx}] requires string 'name'"));
                };
                let layer = &mut ctrl.layers[li];
                let Some(sidx) = find_state_idx(layer, sname) else {
                    return Err(format!("state '{sname}' not found in layer '{lname}'"));
                };
                let sidx_i32 = sidx as i32;
                layer.states.remove(sidx);
                layer
                    .transitions
                    .retain(|t| t.from != sidx_i32 && t.to != sidx_i32);
                for t in &mut layer.transitions {
                    if t.from > sidx_i32 {
                        t.from -= 1;
                    }
                    if t.to > sidx_i32 {
                        t.to -= 1;
                    }
                }
                if layer.default_state == sidx_i32 {
                    layer.default_state = 0;
                } else if layer.default_state > sidx_i32 {
                    layer.default_state -= 1;
                }
            }
            "add_transition" | "set_transition" => {
                let lname = op_obj
                    .get("layer")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("Base");
                let Some(li) = find_layer_idx(ctrl, lname) else {
                    return Err(format!("layer '{lname}' not found"));
                };
                let (Some(from_s), Some(to_s)) = (
                    op_obj.get("from").and_then(JsonValue::as_str),
                    op_obj.get("to").and_then(JsonValue::as_str),
                ) else {
                    return Err(format!("ops[{idx}] requires string 'from' and 'to'"));
                };
                let layer = &mut ctrl.layers[li];
                let from_idx = if from_s == "Any State" {
                    -1
                } else {
                    match find_state_idx(layer, from_s) {
                        Some(i) => i as i32,
                        None => {
                            return Err(format!("ops[{idx}]: source state '{from_s}' not found"));
                        }
                    }
                };
                let to_idx = match find_state_idx(layer, to_s) {
                    Some(i) => i as i32,
                    None => {
                        return Err(format!("ops[{idx}]: target state '{to_s}' not found"));
                    }
                };

                let mut tr = AnimatorTransition {
                    from: from_idx,
                    to: to_idx,
                    ..AnimatorTransition::default()
                };
                if let Some(d) = op_obj.get("duration").and_then(JsonValue::as_f64) {
                    tr.duration = d as f32;
                }
                if let Some(fd) = op_obj.get("fixed_duration").and_then(JsonValue::as_bool) {
                    tr.fixed_duration = fd;
                }
                if let Some(off) = op_obj.get("offset").and_then(JsonValue::as_f64) {
                    tr.offset = off as f32;
                }
                if let Some(het) = op_obj.get("has_exit_time").and_then(JsonValue::as_bool) {
                    tr.has_exit_time = het;
                }
                if let Some(et) = op_obj.get("exit_time").and_then(JsonValue::as_f64) {
                    tr.exit_time = et as f32;
                }
                if let Some(arr) = op_obj.get("conditions").and_then(JsonValue::as_array) {
                    for c in arr {
                        let cond = if let Some(cobj) = c.as_object() {
                            let (Some(p), Some(m)) = (
                                cobj.get("parameter").and_then(JsonValue::as_str),
                                cobj.get("mode").and_then(JsonValue::as_str),
                            ) else {
                                return Err(format!(
                                    "ops[{idx}]: condition object requires 'parameter' and 'mode'"
                                ));
                            };
                            let mode = AnimatorConditionMode::from_mtext_str(m).ok_or_else(|| {
                                format!(
                                    "ops[{idx}]: invalid condition mode '{m}' \
                                     (valid: if, ifnot, greater, less, equals, notequal)"
                                )
                            })?;
                            let threshold = cobj
                                .get("threshold")
                                .and_then(JsonValue::as_f64)
                                .unwrap_or(0.0) as f32;
                            AnimatorCondition {
                                parameter: p.to_owned(),
                                mode,
                                threshold,
                            }
                        } else if let Some(carr) = c.as_array()
                            && carr.len() >= 2
                            && let (Some(p), Some(m)) = (carr[0].as_str(), carr[1].as_str())
                        {
                            let mode = AnimatorConditionMode::from_mtext_str(m).ok_or_else(|| {
                                format!(
                                    "ops[{idx}]: invalid condition mode '{m}' \
                                     (valid: if, ifnot, greater, less, equals, notequal)"
                                )
                            })?;
                            let threshold = carr
                                .get(2)
                                .and_then(JsonValue::as_f64)
                                .unwrap_or(0.0) as f32;
                            AnimatorCondition {
                                parameter: p.to_owned(),
                                mode,
                                threshold,
                            }
                        } else {
                            return Err(format!(
                                "ops[{idx}]: each condition must be [param, mode, threshold?] \
                                 or {{parameter, mode, threshold?}}"
                            ));
                        };
                        tr.conditions.push(cond);
                    }
                }
                if op == "set_transition" {
                    if let Some(existing) = layer
                        .transitions
                        .iter_mut()
                        .find(|t| t.from == from_idx && t.to == to_idx)
                    {
                        *existing = tr;
                    } else {
                        layer.transitions.push(tr);
                    }
                } else {
                    layer.transitions.push(tr);
                }
            }
            "remove_transition" => {
                let lname = op_obj
                    .get("layer")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("Base");
                let Some(li) = find_layer_idx(ctrl, lname) else {
                    return Err(format!("layer '{lname}' not found"));
                };
                let from_s = op_obj.get("from").and_then(JsonValue::as_str).unwrap_or("");
                let to_s = op_obj.get("to").and_then(JsonValue::as_str).unwrap_or("");
                let layer = &mut ctrl.layers[li];
                let from_idx = if from_s == "Any State" {
                    -1
                } else {
                    find_state_idx(layer, from_s).map(|i| i as i32).unwrap_or(-2)
                };
                let to_idx = find_state_idx(layer, to_s).map(|i| i as i32).unwrap_or(-2);
                layer
                    .transitions
                    .retain(|t| !(t.from == from_idx && t.to == to_idx));
            }
            _ => {
                return Err(format!(
                    "ops[{idx}]: unknown op '{op}' (valid: set_model, set_parameter, \
                     remove_parameter, set_layer, remove_layer, set_state, \
                     remove_state, add_transition, set_transition, remove_transition)"
                ));
            }
        }
    }
    Ok(())
}

/// Full pure-Rust implementation of the `inspect_or_edit_animator` RPC tool.
///
/// Mirrors `InspectOrEditAnimatorTool` in `editor/rpc/tools/authoring_m5.cc`.
pub fn inspect_or_edit_animator_rpc(
    project_root: &Path,
    args: &JsonValue,
) -> AnimatorRpcResponse {
    let Some(obj) = args.as_object() else {
        return AnimatorRpcResponse::error("arguments must be an object");
    };
    let Some(raw_path) = obj.get("path").and_then(JsonValue::as_str) else {
        return AnimatorRpcResponse::error("path is required (res:// path to a .manim file)");
    };
    let res_path = normalize_res_path(raw_path);
    if !res_path.ends_with(ANIMATOR_EXTENSION) {
        return AnimatorRpcResponse::error("animator path must end with .manim");
    }
    let Some(abs_path) = resolve_res_path(project_root, &res_path) else {
        return AnimatorRpcResponse::error(format!(
            "animator path '{res_path}' escapes the project root"
        ));
    };

    let create = obj
        .get("create")
        .and_then(JsonValue::as_bool)
        .unwrap_or(false);
    let ops = obj
        .get("ops")
        .and_then(JsonValue::as_array)
        .map(Vec::as_slice)
        .unwrap_or(&[]);
    let has_ops = !ops.is_empty();

    let (mut ctrl, warnings) = if abs_path.exists() {
        match AnimatorController::load(&abs_path) {
            Ok(loaded) => loaded,
            Err(e) => {
                return AnimatorRpcResponse::error(format!("failed to load '{res_path}': {e}"));
            }
        }
    } else if create || has_ops {
        let mut c = AnimatorController::default();
        c.layers.push(AnimatorLayer {
            name: "Base".to_owned(),
            ..AnimatorLayer::default()
        });
        (c, Vec::new())
    } else {
        return AnimatorRpcResponse::error(format!(
            "animator file '{res_path}' does not exist (pass create: true to create it)"
        ));
    };

    if !has_ops && !create {
        return AnimatorRpcResponse::ok(animator_to_rpc_json(&ctrl, &res_path, &warnings));
    }

    if has_ops && let Err(err) = apply_animator_rpc_ops(&mut ctrl, ops) {
        return AnimatorRpcResponse::error(err);
    }

    // Round-trip validate before writing to disk.
    let serialized = ctrl.save_to_string();
    let (reloaded, roundtrip_warnings) = match AnimatorController::parse_str(&serialized) {
        Ok(res) => res,
        Err(e) => {
            return AnimatorRpcResponse::error(format!(
                "generated .manim failed validation: {e}"
            ));
        }
    };

    if ctrl.save(&abs_path).is_err() {
        return AnimatorRpcResponse::error(format!("failed to write '{res_path}'"));
    }

    let mut out = animator_to_rpc_json(&reloaded, &res_path, &roundtrip_warnings);
    out["saved"] = JsonValue::Bool(true);
    AnimatorRpcResponse::ok(out)
}
