// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `.minput` (Input Actions) data model, `mercury-mtext` round-trip
//! serialization, C++ `GameInput` header code generator, editor document with
//! undo/redo, UI state JSON snapshot, and `manage_input_actions` RPC handler.
//!
//! Mirrors C++:
//! - `mercury/input/input_actions.{h,cc}`
//! - `mercury/input/input_actions_codegen.{h,cc}`
//! - `editor/input_actions_window.{h,cc}`
//! - `editor/input_actions_codegen_util.{h,cc}`
//! - `editor/ffi/mercury_editor_ffi.cc` (`me_input_*`)
//! - `editor/rpc/tools/authoring_project.cc` (`manage_input_actions`)

use std::collections::{HashMap, HashSet};
use std::fmt::Write as _;
use std::fs;
use std::io::Write as _;
use std::path::{Component, Path, PathBuf};
use std::sync::OnceLock;
use std::time::{SystemTime, UNIX_EPOCH};

use mercury_mtext::{
    Document, KeySpec, Value, accept_misplaced_keys, check_keys, parse, save_file, write,
};
use serde::{Deserialize, Serialize};
use serde_json::{Value as JsonValue, json};
use thiserror::Error;

/// Default v2 project path for generated input actions header.
pub const DEFAULT_INPUT_HEADER_V2: &str = "res://Source/Generated/game_input.h";
/// Default v1 project path for generated input actions header.
pub const DEFAULT_INPUT_HEADER_V1: &str = "res://src/generated/game_input.h";
/// Default v2 project path for `.minput`.
pub const DEFAULT_INPUT_ACTIONS_V2: &str = "res://Content/Input/actions.minput";
/// File extension for input action assets.
pub const INPUT_ACTIONS_EXTENSION: &str = ".minput";

const MAX_UNDO_STEPS: usize = 200;
const MAX_RPC_OPERATIONS: usize = 200;

const MINPUT_KEYS: KeySpec<'static> = KeySpec {
    tag: "minput",
    attributes: &["format", "editor_version", "header", "class"],
    properties: &[],
    open_properties: false,
};

const INPUT_MAP_KEYS: KeySpec<'static> = KeySpec {
    tag: "map",
    attributes: &["name"],
    properties: &[],
    open_properties: false,
};

const INPUT_ACTION_KEYS: KeySpec<'static> = KeySpec {
    tag: "action",
    attributes: &["name", "type", "control"],
    properties: &["bindings", "composites"],
    open_properties: false,
};

/// Errors produced by `.minput` parsing, file I/O, or document operations.
#[derive(Debug, Error)]
pub enum InputActionsError {
    #[error("parse error: {0}")]
    Parse(String),
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("mtext error: {0}")]
    Mtext(#[from] mercury_mtext::MtextError),
    #[error("invalid path: {0}")]
    InvalidPath(String),
    #[error("no project root configured")]
    NoProject,
    #[error("no input actions file is open")]
    NotOpen,
}

/// How an [`InputActionDesc`] evaluates its bound controls.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum InputActionType {
    #[default]
    Button,
    Value,
    PassThrough,
}

impl InputActionType {
    /// Serialization spelling used in `.minput` files and UI state JSON.
    pub const fn as_mtext_str(self) -> &'static str {
        match self {
            Self::Button => "button",
            Self::Value => "value",
            Self::PassThrough => "passthrough",
        }
    }

    /// Spelling used by the `manage_input_actions` RPC tool.
    pub const fn as_rpc_str(self) -> &'static str {
        match self {
            Self::Button => "button",
            Self::Value => "value",
            Self::PassThrough => "pass_through",
        }
    }

    /// Parses either `.minput` (`"passthrough"`) or RPC (`"pass_through"`) spellings.
    pub fn from_str_lenient(s: &str) -> Self {
        match s.to_ascii_lowercase().as_str() {
            "value" => Self::Value,
            "passthrough" | "pass_through" => Self::PassThrough,
            _ => Self::Button,
        }
    }

    /// Parses strict RPC spellings (`"button"`, `"value"`, `"pass_through"`).
    pub fn from_rpc_str(s: &str) -> Option<Self> {
        match s {
            "button" => Some(Self::Button),
            "value" => Some(Self::Value),
            "pass_through" => Some(Self::PassThrough),
            _ => None,
        }
    }

    /// Converts an FFI integer ID (`0 = button`, `1 = value`, `2 = passthrough`).
    pub const fn from_type_id(type_id: i32) -> Self {
        match type_id {
            1 => Self::Value,
            2 => Self::PassThrough,
            _ => Self::Button,
        }
    }

    /// Converts to an FFI integer ID.
    pub const fn to_type_id(self) -> i32 {
        match self {
            Self::Button => 0,
            Self::Value => 1,
            Self::PassThrough => 2,
        }
    }
}

/// 2D directional composite binding (`up`, `down`, `left`, `right`).
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct Composite2D {
    #[serde(default)]
    pub up: Vec<String>,
    #[serde(default)]
    pub down: Vec<String>,
    #[serde(default)]
    pub left: Vec<String>,
    #[serde(default)]
    pub right: Vec<String>,
}

impl Composite2D {
    /// Returns a mutable reference to part `0=up, 1=down, 2=left, 3=right`.
    pub fn part_mut(&mut self, part: i32) -> Option<&mut Vec<String>> {
        match part {
            0 => Some(&mut self.up),
            1 => Some(&mut self.down),
            2 => Some(&mut self.left),
            3 => Some(&mut self.right),
            _ => None,
        }
    }

    /// Returns a shared reference to part `0=up, 1=down, 2=left, 3=right`.
    pub fn part(&self, part: i32) -> Option<&[String]> {
        match part {
            0 => Some(&self.up),
            1 => Some(&self.down),
            2 => Some(&self.left),
            3 => Some(&self.right),
            _ => None,
        }
    }
}

/// Description of a single input action in a `.minput` asset.
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct InputActionDesc {
    pub map: String,
    pub name: String,
    #[serde(rename = "type")]
    pub action_type: InputActionType,
    pub vector2: bool,
    #[serde(default)]
    pub bindings: Vec<String>,
    #[serde(default)]
    pub composites: Vec<Composite2D>,
}

impl InputActionDesc {
    /// Returns `"Map/Action"` or bare `"Action"` when `map` is empty.
    pub fn full_name(&self) -> String {
        if self.map.is_empty() {
            self.name.clone()
        } else {
            format!("{}/{}", self.map, self.name)
        }
    }
}

/// Pure data representation of a `.minput` file (mirrors `Mercury::InputActionsDesc`).
#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct InputActionsDesc {
    /// Every map in display order, including maps with no actions yet.
    pub maps: Vec<String>,
    /// All actions across all maps.
    pub actions: Vec<InputActionDesc>,
    /// Generated C++ header `res://` path (`""` disables header generation).
    pub header: String,
    /// Generated C++ struct name (defaults to `"GameInput"` when empty).
    pub class_name: String,
}

impl InputActionsDesc {
    /// Builds the default template matching `Templates::DefaultInputActions`.
    pub fn default_template(default_input_header: impl Into<String>) -> Self {
        Self {
            maps: vec!["Player".to_owned()],
            actions: vec![
                InputActionDesc {
                    map: "Player".to_owned(),
                    name: "Move".to_owned(),
                    action_type: InputActionType::Value,
                    vector2: true,
                    bindings: vec!["<Gamepad>/leftStick".to_owned()],
                    composites: vec![Composite2D {
                        up: vec!["<Keyboard>/w".to_owned(), "<Keyboard>/upArrow".to_owned()],
                        down: vec!["<Keyboard>/s".to_owned(), "<Keyboard>/downArrow".to_owned()],
                        left: vec!["<Keyboard>/a".to_owned(), "<Keyboard>/leftArrow".to_owned()],
                        right: vec![
                            "<Keyboard>/d".to_owned(),
                            "<Keyboard>/rightArrow".to_owned(),
                        ],
                    }],
                },
                InputActionDesc {
                    map: "Player".to_owned(),
                    name: "Look".to_owned(),
                    action_type: InputActionType::Value,
                    vector2: true,
                    bindings: vec![
                        "<Mouse>/delta".to_owned(),
                        "<Gamepad>/rightStick".to_owned(),
                    ],
                    composites: Vec::new(),
                },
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
                    name: "Fire".to_owned(),
                    action_type: InputActionType::Button,
                    vector2: false,
                    bindings: vec![
                        "<Mouse>/leftButton".to_owned(),
                        "<Gamepad>/rightTrigger".to_owned(),
                    ],
                    composites: Vec::new(),
                },
            ],
            header: default_input_header.into(),
            class_name: "GameInput".to_owned(),
        }
    }
}

// --------------------------------------------------------- Control Paths ---

const NAMED_KEYS: &[&str] = &[
    "space",
    "enter",
    "numpadEnter",
    "escape",
    "tab",
    "backspace",
    "backquote",
    "quote",
    "semicolon",
    "comma",
    "period",
    "slash",
    "backslash",
    "leftBracket",
    "rightBracket",
    "minus",
    "equals",
    "upArrow",
    "downArrow",
    "leftArrow",
    "rightArrow",
    "leftShift",
    "rightShift",
    "leftCtrl",
    "rightCtrl",
    "leftAlt",
    "rightAlt",
    "leftMeta",
    "rightMeta",
    "capsLock",
    "delete",
    "insert",
    "home",
    "end",
    "pageUp",
    "pageDown",
];

const MOUSE_CONTROLS: &[&str] = &[
    "leftButton",
    "rightButton",
    "middleButton",
    "delta",
    "delta/x",
    "delta/y",
    "scroll",
    "scroll/y",
    "position",
];

const GAMEPAD_BUTTONS: &[&str] = &[
    "buttonSouth",
    "buttonEast",
    "buttonWest",
    "buttonNorth",
    "leftShoulder",
    "rightShoulder",
    "select",
    "start",
    "leftStickPress",
    "rightStickPress",
    "dpad/up",
    "dpad/down",
    "dpad/left",
    "dpad/right",
];

const GAMEPAD_CONTROLS: &[&str] = &[
    "leftStick",
    "rightStick",
    "leftStick/x",
    "leftStick/y",
    "rightStick/x",
    "rightStick/y",
    "leftTrigger",
    "rightTrigger",
    "dpad",
];

/// Every control path understood by Mercury's input runtime, in canonical picker order.
///
/// Mirrors `Mercury::KnownControlPaths()`.
pub fn known_control_paths() -> &'static [String] {
    static PATHS: OnceLock<Vec<String>> = OnceLock::new();
    PATHS.get_or_init(|| {
        let mut paths = Vec::new();
        for c in b'a'..=b'z' {
            paths.push(format!("<Keyboard>/{}", c as char));
        }
        for c in b'0'..=b'9' {
            paths.push(format!("<Keyboard>/{}", c as char));
        }
        for &name in NAMED_KEYS {
            paths.push(format!("<Keyboard>/{name}"));
        }
        paths.push("<Keyboard>/shift".to_owned());
        paths.push("<Keyboard>/ctrl".to_owned());
        paths.push("<Keyboard>/anyKey".to_owned());
        for n in 1..=12 {
            paths.push(format!("<Keyboard>/f{n}"));
        }
        for n in 0..=9 {
            paths.push(format!("<Keyboard>/numpad{n}"));
        }
        for &name in MOUSE_CONTROLS {
            paths.push(format!("<Mouse>/{name}"));
        }
        for &name in GAMEPAD_BUTTONS {
            paths.push(format!("<Gamepad>/{name}"));
        }
        for &name in GAMEPAD_CONTROLS {
            paths.push(format!("<Gamepad>/{name}"));
        }
        paths
    })
}

fn all_control_paths_with_aliases() -> &'static [String] {
    static ALL: OnceLock<Vec<String>> = OnceLock::new();
    ALL.get_or_init(|| {
        let mut out = known_control_paths().to_vec();
        for alias in [
            "<Pointer>/delta",
            "<Pointer>/delta/x",
            "<Pointer>/delta/y",
            "<Pointer>/scroll",
            "<Pointer>/scroll/y",
            "<Pointer>/position",
        ] {
            out.push(alias.to_owned());
        }
        out
    })
}

/// Normalizes a control path to lowercase and maps device aliases
/// (`<Pointer>` -> `<Mouse>`, `<XInputController>` / `<DualShockGamepad>` -> `<Gamepad>`).
pub fn normalize_control_path(path: &str) -> String {
    let lower = path.to_ascii_lowercase();
    for (from, to) in [
        ("<pointer>/", "<mouse>/"),
        ("<xinputcontroller>/", "<gamepad>/"),
        ("<dualshockgamepad>/", "<gamepad>/"),
    ] {
        if let Some(rest) = lower.strip_prefix(from) {
            return format!("{to}{rest}");
        }
    }
    lower
}

/// Validates a control path against [`known_control_paths`] (with device aliases).
/// Returns `Err((message, suggestion))` on an unknown control path.
pub fn validate_control_path(path: &str) -> Result<(), (String, Option<String>)> {
    let normalized = normalize_control_path(path);
    for known in known_control_paths() {
        if normalized == known.to_ascii_lowercase() {
            return Ok(());
        }
    }
    let best = closest_match(path, all_control_paths_with_aliases());
    let msg = format!("unknown control path \"{path}\"{}", did_you_mean(&best));
    Err((msg, best))
}

// --------------------------------------------------- .minput Serialization ---

fn string_array_value(strings: &[String]) -> Value {
    Value::Array(strings.iter().cloned().map(Value::String).collect())
}

fn extract_strings(value: Option<&Value>) -> Vec<String> {
    let Some(val) = value else {
        return Vec::new();
    };
    if let Some(s) = val.as_str() {
        return vec![s.to_owned()];
    }
    if let Some(arr) = val.as_array() {
        return arr
            .iter()
            .filter_map(|v| v.as_str().map(str::to_owned))
            .collect();
    }
    Vec::new()
}

/// Converts an [`InputActionsDesc`] into a canonical [`mercury_mtext::Document`].
pub fn to_mtext_document(desc: &InputActionsDesc) -> Document {
    let mut doc = Document::new();
    {
        let header = &mut doc.add("minput").attributes;
        header.set("format", 2_i64);
        if !desc.class_name.is_empty() {
            header.set("class", desc.class_name.clone());
        }
        if !desc.header.is_empty() {
            header.set("header", desc.header.clone());
        }
    }
    for map in &desc.maps {
        doc.add("map").attributes.set("name", map.clone());
    }
    for action in &desc.actions {
        let section = doc.add("action");
        section.attributes.set("name", action.full_name());
        section
            .attributes
            .set("type", action.action_type.as_mtext_str());
        if action.vector2 {
            section.attributes.set("control", "vector2");
        }
        if !action.bindings.is_empty() {
            section
                .properties
                .set("bindings", string_array_value(&action.bindings));
        }
        if !action.composites.is_empty() {
            let composites = action
                .composites
                .iter()
                .map(|c| {
                    Value::Array(vec![
                        Value::String("2DVector".to_owned()),
                        string_array_value(&c.up),
                        string_array_value(&c.down),
                        string_array_value(&c.left),
                        string_array_value(&c.right),
                    ])
                })
                .collect();
            section
                .properties
                .set("composites", Value::Array(composites));
        }
    }
    doc
}

/// Parses `.minput` `mtext` source text into an [`InputActionsDesc`] plus any key warnings.
pub fn parse_input_actions(
    source: &str,
) -> Result<(InputActionsDesc, Vec<String>), InputActionsError> {
    let mut doc = parse(source).map_err(|e| InputActionsError::Parse(e.to_string()))?;
    let mut warnings = Vec::new();
    for section in &mut doc.sections {
        let spec = match section.tag.as_str() {
            "minput" => Some(&MINPUT_KEYS),
            "map" => Some(&INPUT_MAP_KEYS),
            "action" => Some(&INPUT_ACTION_KEYS),
            _ => None,
        };
        if let Some(spec) = spec {
            for issue in check_keys(section, spec) {
                warnings.push(issue.message());
            }
            accept_misplaced_keys(section, spec);
        }
    }

    let mut out = InputActionsDesc::default();
    let add_map = |maps: &mut Vec<String>, map: &str| {
        if !maps.iter().any(|m| m == map) {
            maps.push(map.to_owned());
        }
    };

    for section in &doc.sections {
        match section.tag.as_str() {
            "minput" => {
                out.header = section.attributes.get_string("header", "");
                out.class_name = section.attributes.get_string("class", "");
            }
            "map" => {
                let name = section.attributes.get_string("name", "");
                add_map(&mut out.maps, &name);
            }
            "action" => {
                let full = section.attributes.get_string("name", "");
                let (map, name) = match full.find('/') {
                    Some(slash) => (full[..slash].to_owned(), full[slash + 1..].to_owned()),
                    None => (String::new(), full),
                };
                let type_name = section
                    .attributes
                    .get_string("type", "button")
                    .to_ascii_lowercase();
                let action_type = match type_name.as_str() {
                    "value" => InputActionType::Value,
                    "passthrough" => InputActionType::PassThrough,
                    _ => InputActionType::Button,
                };
                let vector2 = section
                    .attributes
                    .get_string("control", "")
                    .eq_ignore_ascii_case("vector2");
                let bindings = extract_strings(section.properties.get("bindings"));
                let mut composites = Vec::new();
                if let Some(list) = section
                    .properties
                    .get("composites")
                    .and_then(Value::as_array)
                {
                    for item in list {
                        if let Some(parts) = item.as_array()
                            && parts.len() >= 5
                        {
                            composites.push(Composite2D {
                                up: extract_strings(Some(&parts[1])),
                                down: extract_strings(Some(&parts[2])),
                                left: extract_strings(Some(&parts[3])),
                                right: extract_strings(Some(&parts[4])),
                            });
                        }
                    }
                }
                add_map(&mut out.maps, &map);
                out.actions.push(InputActionDesc {
                    map,
                    name,
                    action_type,
                    vector2,
                    bindings,
                    composites,
                });
            }
            _ => {}
        }
    }

    Ok((out, warnings))
}

/// Serializes an [`InputActionsDesc`] to canonical `.minput` `mtext` format 2 text.
pub fn serialize_input_actions(desc: &InputActionsDesc) -> String {
    write(&to_mtext_document(desc))
}

/// Atomically saves an [`InputActionsDesc`] to disk using `mercury-mtext`.
pub fn save_input_actions(
    path: impl AsRef<Path>,
    desc: &InputActionsDesc,
) -> Result<(), InputActionsError> {
    save_file(path, &to_mtext_document(desc))?;
    Ok(())
}

// -------------------------------------------------- C++ Header Codegen ---

/// Output of [`generate_input_actions_cpp`].
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct GeneratedHeader {
    pub source: String,
    pub errors: Vec<String>,
}

/// Result of [`write_input_actions_header`].
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HeaderWriteResult {
    pub written: bool,
    pub errors: Vec<String>,
}

/// Converts an action or map display name to a PascalCase C++ identifier.
///
/// Mirrors `Mercury::InputActionIdentifier` in `mercury/input/input_actions_codegen.cc`.
pub fn input_action_identifier(name: &str) -> String {
    let mut out = String::with_capacity(name.len());
    let mut upper = true;
    for b in name.bytes() {
        if !b.is_ascii_alphanumeric() && b != b'_' {
            upper = true;
            continue;
        }
        let ch = if upper { b.to_ascii_uppercase() } else { b };
        out.push(ch as char);
        upper = false;
    }
    if out.is_empty() {
        return "Default".to_owned();
    }
    if out.as_bytes()[0].is_ascii_digit() {
        out.insert(0, '_');
    }
    out
}

fn is_ascii_control(b: u8) -> bool {
    b <= 0x1F || b == 0x7F
}

fn sanitize_comment(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        let b = bytes[i];
        if is_ascii_control(b) {
            out.push(b' ');
        } else if b == 0xC2 && i + 1 < bytes.len() && (0x80..=0x9F).contains(&bytes[i + 1]) {
            out.push(b' ');
            i += 1;
        } else {
            out.push(b);
        }
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn quote_cpp(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len() + 2);
    out.push(b'"');
    let mut i = 0;
    while i < bytes.len() {
        let b = bytes[i];
        match b {
            b'"' => out.extend_from_slice(b"\\\""),
            b'\\' => out.extend_from_slice(b"\\\\"),
            b'\n' => out.extend_from_slice(b"\\n"),
            b'\r' => out.extend_from_slice(b"\\r"),
            b'\t' => out.extend_from_slice(b"\\t"),
            _ if is_ascii_control(b) => {
                let esc = format!("\\{:03o}", b);
                out.extend_from_slice(esc.as_bytes());
            }
            0xC2 if i + 1 < bytes.len() && (0x80..=0x9F).contains(&bytes[i + 1]) => {
                let esc = format!("\\{:03o}\\{:03o}", b, bytes[i + 1]);
                out.extend_from_slice(esc.as_bytes());
                i += 1;
            }
            _ => out.push(b),
        }
        i += 1;
    }
    out.push(b'"');
    String::from_utf8_lossy(&out).into_owned()
}

/// Generates the C++ `GameInput` header from `desc`, matching
/// `Mercury::GenerateInputActionsCpp` byte-for-byte.
pub fn generate_input_actions_cpp(
    desc: &InputActionsDesc,
    class_name: &str,
    source_path: &str,
) -> GeneratedHeader {
    let mut errors = Vec::new();
    let type_name = input_action_identifier(class_name);
    let clean_source_path = sanitize_comment(source_path);

    let mut maps: Vec<(String, Vec<&InputActionDesc>)> = Vec::new();
    let mut map_names: HashMap<String, String> = HashMap::new();
    for map in &desc.maps {
        let id = input_action_identifier(map);
        if id == type_name {
            errors.push(format!("map \"{map}\" collides with class name {type_name}"));
            continue;
        }
        if let Some(prev) = map_names.get(&id) {
            errors.push(format!("maps \"{prev}\" and \"{map}\" are both {id}"));
            continue;
        }
        map_names.insert(id.clone(), map.clone());
        maps.push((id, Vec::new()));
    }

    for action in &desc.actions {
        let id = input_action_identifier(&action.map);
        for (map_id, actions) in &mut maps {
            if *map_id == id && map_names.get(map_id).is_some_and(|m| m == &action.map) {
                actions.push(action);
            }
        }
    }

    let mut unique_actions: Vec<(&str, Vec<(String, String)>)> = Vec::with_capacity(maps.len());
    for (map_id, actions) in &maps {
        let mut action_ids = HashSet::new();
        let mut entries = Vec::new();
        for action in actions {
            let id = input_action_identifier(&action.name);
            if id == "Enable" || id == "Disable" {
                errors.push(format!(
                    "action \"{}\" in \"{}\" collides with generated {}() method",
                    action.name, action.map, id
                ));
                continue;
            }
            if !action_ids.insert(id.clone()) {
                errors.push(format!(
                    "two actions in \"{}\" are both {}",
                    action.map, id
                ));
                continue;
            }
            let full_name = action.full_name();
            entries.push((id, full_name));
        }
        unique_actions.push((map_id.as_str(), entries));
    }

    let mut s = String::new();
    s.push_str(
        "// This Source Code Form is subject to the terms of the Mozilla Public\n\
         // License, v. 2.0. If a copy of the MPL was not distributed with this\n\
         // file, You can obtain one at https://mozilla.org/MPL/2.0/.\n\n",
    );
    let _ = writeln!(s, "// Generated by Mercury from {clean_source_path}. Do not edit.");
    s.push_str("#pragma once\n\n");
    s.push_str("#include <string_view>\n\n");
    s.push_str("#include \"input/input_actions.h\"\n\n");
    let _ = writeln!(s, "struct {type_name} {{");

    for (map_id, entries) in &unique_actions {
        let _ = writeln!(s, "  struct {map_id}Actions {{");
        for (action_id, _) in entries {
            let _ = writeln!(s, "    Mercury::InputAction* {action_id};");
        }
        let quoted_map = quote_cpp(map_names.get(*map_id).map(String::as_str).unwrap_or(""));
        s.push('\n');
        let _ = write!(
            s,
            "    void Enable(Mercury::InputActionAsset& asset) const {{\n\
             \x20     asset.EnableMap({quoted_map});\n\
             \x20   }}\n"
        );
        let _ = write!(
            s,
            "    void Disable(Mercury::InputActionAsset& asset) const {{\n\
             \x20     asset.DisableMap({quoted_map});\n\
             \x20   }}\n"
        );
        let _ = writeln!(s, "  }} {map_id};\n");
    }

    let mut wrote_constexpr = false;
    for (map_id, entries) in &unique_actions {
        for (action_id, full_name) in entries {
            let quoted_full = quote_cpp(full_name);
            let _ = writeln!(
                s,
                "  static constexpr std::string_view k{map_id}{action_id} = {quoted_full};"
            );
            wrote_constexpr = true;
        }
    }
    if wrote_constexpr {
        s.push('\n');
    }

    if unique_actions.is_empty() {
        let _ = writeln!(s, "  explicit {type_name}(Mercury::InputActionAsset&) {{}}");
    } else {
        let _ = write!(s, "  explicit {type_name}(Mercury::InputActionAsset& asset)");
        for (idx, (map_id, entries)) in unique_actions.iter().enumerate() {
            s.push_str(if idx == 0 { "\n      : " } else { ",\n        " });
            let _ = write!(s, "{map_id}{{");
            for (action_idx, (_, full_name)) in entries.iter().enumerate() {
                if action_idx > 0 {
                    s.push_str(", ");
                }
                let quoted_full = quote_cpp(full_name);
                let _ = write!(s, "asset.Find({quoted_full})");
            }
            s.push('}');
        }
        s.push_str(" {}\n");
    }
    s.push_str("};\n");

    GeneratedHeader { source: s, errors }
}

/// Converts a CamelCase / PascalCase identifier to `snake_case`, matching
/// `Mercury::Templates::ToSnakeCase`.
pub fn to_snake_case(name: &str) -> String {
    let bytes = name.as_bytes();
    let mut out = String::with_capacity(bytes.len() + 4);
    for (i, &b) in bytes.iter().enumerate() {
        if b.is_ascii_uppercase() {
            let prev_lower =
                i > 0 && (bytes[i - 1].is_ascii_lowercase() || bytes[i - 1].is_ascii_digit());
            let next_lower = i + 1 < bytes.len() && bytes[i + 1].is_ascii_lowercase();
            if !out.is_empty() && !out.ends_with('_') && (prev_lower || (next_lower && i > 0)) {
                out.push('_');
            }
            out.push(b.to_ascii_lowercase() as char);
        } else {
            out.push(b as char);
        }
    }
    out
}

/// Validates a C++ class identifier using the same rules as `Templates::IsValidIdentifier`.
pub fn is_valid_cpp_identifier(name: &str) -> bool {
    if name.is_empty() || name.len() > 64 {
        return false;
    }
    let bytes = name.as_bytes();
    if !bytes[0].is_ascii_alphabetic() {
        return false;
    }
    if !bytes.iter().all(|b| b.is_ascii_alphanumeric() || *b == b'_') {
        return false;
    }
    if name.contains("__") {
        return false;
    }
    const RESERVED: &[&str] = &[
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break",
        "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class", "co_await",
        "co_return", "co_yield", "compl", "concept", "const", "consteval", "constexpr",
        "constinit", "const_cast", "continue", "decltype", "default", "delete", "do", "double",
        "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "float", "for",
        "friend", "goto", "if", "inline", "int", "long", "mutable", "namespace", "new",
        "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private", "protected",
        "public", "register", "reinterpret_cast", "requires", "return", "short", "signed",
        "sizeof", "static", "static_assert", "static_cast", "struct", "switch", "template",
        "this", "thread_local", "throw", "true", "try", "typedef", "typeid", "typename", "union",
        "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
        "Behaviour", "System", "EditorExtension", "AppHook",
    ];
    !RESERVED.contains(&name)
}

/// Writes `text` atomically to `file` only if the existing contents differ.
fn write_if_changed(file: &Path, text: &str) -> bool {
    if let Ok(current) = fs::read_to_string(file)
        && current == text
    {
        return true;
    }
    write_file_atomic(file, text).is_ok()
}

pub(crate) fn write_file_atomic(path: &Path, content: &str) -> std::io::Result<()> {
    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    if !parent.as_os_str().is_empty() {
        fs::create_dir_all(parent)?;
    }
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let file_name = path
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("mercury");
    let tmp_path = parent.join(format!(".{file_name}.{}.{stamp}.tmp", std::process::id()));
    let write_res = (|| -> std::io::Result<()> {
        let mut f = fs::File::create(&tmp_path)?;
        f.write_all(content.as_bytes())?;
        f.sync_all()?;
        Ok(())
    })();
    if let Err(err) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }
    if let Err(err) = fs::rename(&tmp_path, path) {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }
    Ok(())
}

/// Resolves a `res://...` path inside `project_root`, returning `None` if the
/// path is not a `res://` path or attempts to escape `project_root`.
pub(crate) fn resolve_res_path(project_root: &Path, res_path: &str) -> Option<PathBuf> {
    let rel = res_path.strip_prefix("res://")?;
    if rel.is_empty() || rel.contains('\0') {
        return None;
    }
    let mut joined = project_root.to_path_buf();
    let mut has_component = false;
    for comp in Path::new(rel).components() {
        match comp {
            Component::Normal(part) => {
                joined.push(part);
                has_component = true;
            }
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => return None,
        }
    }
    if !has_component {
        return None;
    }
    // If project_root exists, ensure no existing ancestor symlink escapes it.
    if let Ok(canon_root) = fs::canonicalize(project_root) {
        let mut probe = joined.as_path();
        while !probe.exists() {
            match probe.parent() {
                Some(p) if !p.as_os_str().is_empty() => probe = p,
                _ => break,
            }
        }
        if probe.exists()
            && let Ok(canon_probe) = fs::canonicalize(probe)
            && !canon_probe.starts_with(&canon_root)
        {
            return None;
        }
    }
    Some(joined)
}

/// Generates and writes the C++ header named by `desc.header` into `project_root`.
///
/// Mirrors `Mercury::WriteInputActionsHeader`.
pub fn write_input_actions_header(
    project_root: &Path,
    desc: &InputActionsDesc,
    source_path: &str,
) -> HeaderWriteResult {
    if desc.header.is_empty() {
        return HeaderWriteResult::default();
    }
    let class_name = if desc.class_name.is_empty() {
        "GameInput"
    } else {
        desc.class_name.as_str()
    };
    let generated = generate_input_actions_cpp(desc, class_name, source_path);
    if !generated.errors.is_empty() {
        return HeaderWriteResult {
            written: false,
            errors: generated.errors,
        };
    }
    let Some(target) = resolve_res_path(project_root, &desc.header) else {
        return HeaderWriteResult {
            written: false,
            errors: Vec::new(),
        };
    };
    let written = write_if_changed(&target, &generated.source);
    HeaderWriteResult {
        written,
        errors: Vec::new(),
    }
}

// --------------------------------------------------- InputActionsDoc ---

/// Which element is currently selected in the Input Actions sub-editor.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum InputSelectionKind {
    #[default]
    None,
    Action,
    Binding,
    Composite,
}

impl InputSelectionKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::Action => "action",
            Self::Binding => "binding",
            Self::Composite => "composite",
        }
    }

    pub const fn from_id(kind: i32) -> Self {
        match kind {
            1 => Self::Action,
            2 => Self::Binding,
            3 => Self::Composite,
            _ => Self::None,
        }
    }
}

/// Current selection inside [`InputActionsDoc`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub struct InputSelection {
    pub kind: InputSelectionKind,
    /// Index into `desc.actions` (`-1` when none).
    pub action: i32,
    /// Binding or composite index within the selected action (`-1` when none).
    pub index: i32,
}

impl Default for InputSelection {
    fn default() -> Self {
        Self {
            kind: InputSelectionKind::None,
            action: -1,
            index: -1,
        }
    }
}

#[derive(Debug, Clone, Default)]
struct InputSnapshot {
    desc: InputActionsDesc,
    selected_map: i32,
    selection: InputSelection,
}

/// Interactive `.minput` sub-editor document with full editing, undo/redo,
/// dirty tracking, C++ header generation, UI JSON snapshot, and RPC support.
///
/// Mirrors `Mercury::InputActionsWindow`.
#[derive(Debug, Clone)]
pub struct InputActionsDoc {
    project_root: Option<PathBuf>,
    project_actions_path: Option<String>,
    default_generated_dir: String,
    path: String,
    desc: InputActionsDesc,
    dirty: bool,
    selected_map: i32,
    selection: InputSelection,
    header_errors: Vec<String>,
    undo: Vec<InputSnapshot>,
    redo: Vec<InputSnapshot>,
    last_committed: InputSnapshot,
    edit_open: bool,
    state_revision: u64,
}

impl Default for InputActionsDoc {
    fn default() -> Self {
        Self::new()
    }
}

impl InputActionsDoc {
    pub fn new() -> Self {
        Self {
            project_root: None,
            project_actions_path: None,
            default_generated_dir: "res://src/generated/".to_owned(),
            path: String::new(),
            desc: InputActionsDesc::default(),
            dirty: false,
            selected_map: 0,
            selection: InputSelection::default(),
            header_errors: Vec::new(),
            undo: Vec::new(),
            redo: Vec::new(),
            last_committed: InputSnapshot::default(),
            edit_open: false,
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

    pub fn set_project_actions_path(&mut self, path: Option<String>) {
        self.project_actions_path = path;
        self.state_revision += 1;
    }

    pub fn project_actions_path(&self) -> Option<&str> {
        self.project_actions_path.as_deref()
    }

    /// Configures the default directory used when `set_generate_header(true)` is called
    /// (e.g. `"res://Source/Generated/"` for v2 or `"res://src/generated/"` for v1).
    pub fn set_default_generated_dir(&mut self, dir: impl Into<String>) {
        let mut d = dir.into();
        if !d.ends_with('/') {
            d.push('/');
        }
        self.default_generated_dir = d;
    }

    // ------------------------------------------------------------ Document ---

    /// Opens a `.minput` file by `res://` path relative to `project_root`.
    pub fn open(&mut self, res_path: &str) -> Result<(), InputActionsError> {
        let root = self
            .project_root
            .as_deref()
            .ok_or(InputActionsError::NoProject)?;
        let abs = resolve_res_path(root, res_path)
            .ok_or_else(|| InputActionsError::InvalidPath(res_path.to_owned()))?;
        let text = fs::read_to_string(&abs).map_err(|source| InputActionsError::Io {
            path: abs,
            source,
        })?;
        self.open_from_str(res_path, &text)
    }

    /// Opens a `.minput` document directly from in-memory `mtext` source.
    pub fn open_from_str(&mut self, res_path: &str, source: &str) -> Result<(), InputActionsError> {
        let (desc, _warnings) = parse_input_actions(source)?;
        self.desc = desc;
        self.path = res_path.to_owned();
        self.dirty = false;
        self.selected_map = 0;
        self.selection = InputSelection::default();
        self.undo.clear();
        self.redo.clear();
        self.edit_open = false;
        self.last_committed = self.snapshot();
        self.header_errors.clear();
        self.state_revision += 1;
        Ok(())
    }

    /// Opens a `.minput` document directly from an [`InputActionsDesc`].
    pub fn open_desc(&mut self, res_path: impl Into<String>, desc: InputActionsDesc) {
        self.desc = desc;
        self.path = res_path.into();
        self.dirty = false;
        self.selected_map = 0;
        self.selection = InputSelection::default();
        self.undo.clear();
        self.redo.clear();
        self.edit_open = false;
        self.last_committed = self.snapshot();
        self.header_errors.clear();
        self.state_revision += 1;
    }

    pub fn close(&mut self) {
        self.path.clear();
        self.desc = InputActionsDesc::default();
        self.dirty = false;
        self.selected_map = 0;
        self.selection = InputSelection::default();
        self.undo.clear();
        self.redo.clear();
        self.edit_open = false;
        self.last_committed = InputSnapshot::default();
        self.header_errors.clear();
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

    pub fn desc(&self) -> &InputActionsDesc {
        &self.desc
    }

    pub fn header_errors(&self) -> &[String] {
        &self.header_errors
    }

    /// Serializes the current document to canonical `.minput` text.
    pub fn serialize(&self) -> String {
        serialize_input_actions(&self.desc)
    }

    /// Generates the C++ header source in memory (without touching disk).
    pub fn generate_header(&self) -> GeneratedHeader {
        let class_name = if self.desc.class_name.is_empty() {
            "GameInput"
        } else {
            self.desc.class_name.as_str()
        };
        generate_input_actions_cpp(&self.desc, class_name, &self.path)
    }

    /// Saves the `.minput` file atomically to `project_root` and regenerates the C++ header
    /// if `desc.header` is non-empty.
    pub fn save(&mut self) -> Result<(), InputActionsError> {
        if self.path.is_empty() {
            return Err(InputActionsError::NotOpen);
        }
        self.commit_edit();
        let root = self
            .project_root
            .as_deref()
            .ok_or(InputActionsError::NoProject)?;
        let abs = resolve_res_path(root, &self.path)
            .ok_or_else(|| InputActionsError::InvalidPath(self.path.clone()))?;
        save_input_actions(&abs, &self.desc)?;
        self.dirty = false;
        if !self.desc.header.is_empty() {
            let res = self.write_header();
            if !res.written {
                return Err(InputActionsError::InvalidPath(if !res.errors.is_empty() {
                    res.errors.join("; ")
                } else {
                    format!("could not write {}", self.desc.header)
                }));
            }
        }
        self.state_revision += 1;
        Ok(())
    }

    /// Writes the generated C++ header to disk (if `desc.header` is non-empty and
    /// `project_root` is set). Updates `header_errors` and bumps `state_revision`.
    pub fn write_header(&mut self) -> HeaderWriteResult {
        let Some(root) = self.project_root.as_deref() else {
            return HeaderWriteResult::default();
        };
        if self.desc.header.is_empty() {
            return HeaderWriteResult::default();
        }
        let result = write_input_actions_header(root, &self.desc, &self.path);
        self.header_errors = result.errors.clone();
        self.state_revision += 1;
        result
    }

    pub fn is_project_actions(&self) -> bool {
        !self.path.is_empty()
            && self
                .project_actions_path
                .as_deref()
                .is_some_and(|p| p == self.path)
    }

    pub fn set_as_project_actions(&mut self) {
        if self.path.is_empty() {
            return;
        }
        self.project_actions_path = Some(self.path.clone());
        self.state_revision += 1;
    }

    // ----------------------------------------------------------- Undo/Redo ---

    fn snapshot(&self) -> InputSnapshot {
        InputSnapshot {
            desc: self.desc.clone(),
            selected_map: self.selected_map,
            selection: self.selection,
        }
    }

    fn checkpoint(&mut self) {
        self.commit_edit();
        let snap = self.snapshot();
        self.undo.push(snap.clone());
        if self.undo.len() > MAX_UNDO_STEPS {
            self.undo.remove(0);
        }
        self.redo.clear();
        self.last_committed = snap;
    }

    pub fn begin_edit(&mut self) {
        if !self.edit_open {
            self.last_committed = self.snapshot();
            self.edit_open = true;
        }
    }

    pub fn commit_edit(&mut self) {
        if !self.edit_open {
            return;
        }
        if self.desc != self.last_committed.desc {
            let committed = std::mem::take(&mut self.last_committed);
            self.undo.push(committed);
            if self.undo.len() > MAX_UNDO_STEPS {
                self.undo.remove(0);
            }
            self.redo.clear();
            self.last_committed = self.snapshot();
        }
        self.edit_open = false;
    }

    fn mark_changed(&mut self, coalesced: bool) {
        if coalesced && !self.edit_open {
            self.begin_edit();
        }
        self.dirty = true;
        if !coalesced {
            self.last_committed = self.snapshot();
        }
        self.state_revision += 1;
    }

    pub fn can_undo(&self) -> bool {
        !self.undo.is_empty()
    }

    pub fn can_redo(&self) -> bool {
        !self.redo.is_empty()
    }

    pub fn undo(&mut self) {
        self.commit_edit();
        let Some(prev) = self.undo.pop() else {
            return;
        };
        self.redo.push(self.snapshot());
        self.desc = prev.desc;
        self.selected_map = prev.selected_map;
        self.selection = prev.selection;
        self.last_committed = self.snapshot();
        self.dirty = true;
        self.state_revision += 1;
    }

    pub fn redo(&mut self) {
        self.commit_edit();
        let Some(next) = self.redo.pop() else {
            return;
        };
        self.undo.push(self.snapshot());
        self.desc = next.desc;
        self.selected_map = next.selected_map;
        self.selection = next.selection;
        self.last_committed = self.snapshot();
        self.dirty = true;
        self.state_revision += 1;
    }

    // ----------------------------------------------------------- Selection ---

    pub fn selected_map_index(&self) -> i32 {
        self.selected_map
    }

    pub fn selected_map(&self) -> &str {
        if self.selected_map < 0 {
            return "";
        }
        self.desc
            .maps
            .get(self.selected_map as usize)
            .map(String::as_str)
            .unwrap_or("")
    }

    pub fn select_map(&mut self, index: i32) {
        if index < 0 || index as usize >= self.desc.maps.len() {
            return;
        }
        if self.selected_map != index {
            self.selected_map = index;
            self.selection = InputSelection::default();
            self.state_revision += 1;
        }
    }

    pub fn current_selection(&self) -> InputSelection {
        self.selection
    }

    pub fn select(&mut self, selection: InputSelection) {
        if self.selection != selection {
            self.selection = selection;
            self.state_revision += 1;
        }
    }

    pub fn select_by_id(&mut self, kind: i32, action_idx: i32, sub_idx: i32) {
        self.select(InputSelection {
            kind: InputSelectionKind::from_id(kind),
            action: action_idx,
            index: sub_idx,
        });
    }

    // ------------------------------------------------------------ Queries ---

    pub fn actions_of(&self, map: &str) -> Vec<usize> {
        self.desc
            .actions
            .iter()
            .enumerate()
            .filter_map(|(i, a)| (a.map == map).then_some(i))
            .collect()
    }

    fn unique_action_name(&self, map: &str, base: &str) -> String {
        let taken = |cand: &str| {
            self.desc
                .actions
                .iter()
                .any(|a| a.map == map && a.name == cand)
        };
        let mut name = base.to_owned();
        let mut i = 1;
        while taken(&name) {
            name = format!("{base}{i}");
            i += 1;
        }
        name
    }

    fn unique_map_name(&self, base: &str) -> String {
        let mut name = base.to_owned();
        let mut i = 1;
        while self.desc.maps.iter().any(|m| m == &name) {
            name = format!("{base}{i}");
            i += 1;
        }
        name
    }

    pub fn is_action_name_taken(&self, action_idx: i32, name: &str) -> bool {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return false;
        }
        let target_map = &self.desc.actions[action_idx as usize].map;
        self.desc
            .actions
            .iter()
            .enumerate()
            .any(|(i, a)| i != action_idx as usize && a.map == *target_map && a.name == name)
    }

    pub fn action_usage_snippet(&self, action_idx: i32) -> String {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return String::new();
        }
        let action = &self.desc.actions[action_idx as usize];
        let class_name = if self.desc.class_name.is_empty() {
            "GameInput".to_owned()
        } else {
            input_action_identifier(&self.desc.class_name)
        };
        let member = if self.desc.header.is_empty() {
            format!("GetInputActions()->Find(\"{}\")", action.full_name())
        } else {
            format!(
                "GetInputActions()->Find({class_name}::k{}{})",
                input_action_identifier(&action.map),
                input_action_identifier(&action.name)
            )
        };
        if action.action_type == InputActionType::Button {
            format!("{member}->WasPressedThisFrame()")
        } else if action.vector2 {
            format!("{member}->ReadValue<glm::vec2>()")
        } else {
            format!("{member}->ReadValue<float>()")
        }
    }

    // ---------------------------------------------------------- Mutations ---

    pub fn add_map(&mut self, name: &str) -> i32 {
        self.checkpoint();
        let base = if name.is_empty() {
            "New action map"
        } else {
            name
        };
        let unique = self.unique_map_name(base);
        self.desc.maps.push(unique);
        self.selected_map = (self.desc.maps.len() - 1) as i32;
        self.selection = InputSelection::default();
        self.mark_changed(false);
        self.selected_map
    }

    pub fn rename_map(&mut self, from: &str, to: &str) -> bool {
        if to.is_empty()
            || to == from
            || to.contains('/')
            || self.desc.maps.iter().any(|m| m == to)
        {
            return false;
        }
        self.checkpoint();
        for m in &mut self.desc.maps {
            if m == from {
                *m = to.to_owned();
            }
        }
        for a in &mut self.desc.actions {
            if a.map == from {
                a.map = to.to_owned();
            }
        }
        self.mark_changed(false);
        true
    }

    pub fn delete_map(&mut self, map: &str) {
        self.checkpoint();
        self.desc.maps.retain(|m| m != map);
        self.desc.actions.retain(|a| a.map != map);
        let max_idx = self.desc.maps.len().saturating_sub(1) as i32;
        self.selected_map = self.selected_map.clamp(0, max_idx);
        self.selection = InputSelection::default();
        self.mark_changed(false);
    }

    pub fn add_action(&mut self, map: &str) -> i32 {
        if self.desc.maps.is_empty() {
            return -1;
        }
        self.checkpoint();
        let action = InputActionDesc {
            map: map.to_owned(),
            name: self.unique_action_name(map, "New action"),
            action_type: InputActionType::Button,
            vector2: false,
            bindings: vec![String::new()],
            composites: Vec::new(),
        };
        let actions = self.actions_of(map);
        let index = actions
            .last()
            .map(|&last| last + 1)
            .unwrap_or(self.desc.actions.len());
        self.desc.actions.insert(index, action);
        self.selection = InputSelection {
            kind: InputSelectionKind::Action,
            action: index as i32,
            index: -1,
        };
        self.mark_changed(false);
        index as i32
    }

    pub fn add_binding(&mut self, action_idx: i32) -> i32 {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return -1;
        }
        self.checkpoint();
        let action = &mut self.desc.actions[action_idx as usize];
        action.bindings.push(String::new());
        let binding_idx = (action.bindings.len() - 1) as i32;
        self.selection = InputSelection {
            kind: InputSelectionKind::Binding,
            action: action_idx,
            index: binding_idx,
        };
        self.mark_changed(false);
        binding_idx
    }

    pub fn add_composite(&mut self, action_idx: i32) -> i32 {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return -1;
        }
        self.checkpoint();
        let action = &mut self.desc.actions[action_idx as usize];
        action.composites.push(Composite2D::default());
        if action.action_type == InputActionType::Button {
            action.action_type = InputActionType::Value;
        }
        action.vector2 = true;
        let comp_idx = (action.composites.len() - 1) as i32;
        self.selection = InputSelection {
            kind: InputSelectionKind::Composite,
            action: action_idx,
            index: comp_idx,
        };
        self.mark_changed(false);
        comp_idx
    }

    pub fn delete_selected(&mut self) {
        if self.selection.action < 0 || self.selection.action as usize >= self.desc.actions.len() {
            return;
        }
        if self.selection.kind == InputSelectionKind::None {
            return;
        }
        self.checkpoint();
        let action_idx = self.selection.action as usize;
        match self.selection.kind {
            InputSelectionKind::Action => {
                self.desc.actions.remove(action_idx);
                self.selection = InputSelection::default();
            }
            InputSelectionKind::Binding => {
                let action = &mut self.desc.actions[action_idx];
                if self.selection.index >= 0
                    && (self.selection.index as usize) < action.bindings.len()
                {
                    action.bindings.remove(self.selection.index as usize);
                }
                self.selection = InputSelection {
                    kind: InputSelectionKind::Action,
                    action: self.selection.action,
                    index: -1,
                };
            }
            InputSelectionKind::Composite => {
                let action = &mut self.desc.actions[action_idx];
                if self.selection.index >= 0
                    && (self.selection.index as usize) < action.composites.len()
                {
                    action.composites.remove(self.selection.index as usize);
                }
                self.selection = InputSelection {
                    kind: InputSelectionKind::Action,
                    action: self.selection.action,
                    index: -1,
                };
            }
            InputSelectionKind::None => return,
        }
        self.mark_changed(false);
    }

    pub fn duplicate_selected(&mut self) {
        if self.selection.action < 0 || self.selection.action as usize >= self.desc.actions.len() {
            return;
        }
        if self.selection.kind == InputSelectionKind::None {
            return;
        }
        self.checkpoint();
        let action_idx = self.selection.action as usize;
        match self.selection.kind {
            InputSelectionKind::Action => {
                let mut copy = self.desc.actions[action_idx].clone();
                copy.name = self.unique_action_name(&copy.map, &copy.name);
                self.desc.actions.insert(action_idx + 1, copy);
                self.selection.action += 1;
            }
            InputSelectionKind::Binding => {
                let action = &mut self.desc.actions[action_idx];
                if self.selection.index >= 0
                    && (self.selection.index as usize) < action.bindings.len()
                {
                    let idx = self.selection.index as usize;
                    let copy = action.bindings[idx].clone();
                    action.bindings.insert(idx + 1, copy);
                    self.selection.index += 1;
                }
            }
            InputSelectionKind::Composite => {
                let action = &mut self.desc.actions[action_idx];
                if self.selection.index >= 0
                    && (self.selection.index as usize) < action.composites.len()
                {
                    let idx = self.selection.index as usize;
                    let copy = action.composites[idx].clone();
                    action.composites.insert(idx + 1, copy);
                    self.selection.index += 1;
                }
            }
            InputSelectionKind::None => return,
        }
        self.mark_changed(false);
    }

    pub fn set_action_name(&mut self, action_idx: i32, new_name: &str, finalize: bool) -> String {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return String::new();
        }
        let idx = action_idx as usize;
        self.begin_edit();
        if finalize {
            let mut sanitized = new_name.replace('/', "");
            if sanitized.is_empty() {
                sanitized = self
                    .last_committed
                    .desc
                    .actions
                    .get(idx)
                    .map(|a| a.name.clone())
                    .unwrap_or_else(|| "Action".to_owned());
            }
            if self.is_action_name_taken(action_idx, &sanitized) {
                let map = self.desc.actions[idx].map.clone();
                sanitized = self.unique_action_name(&map, &sanitized);
            }
            self.desc.actions[idx].name = sanitized;
            self.dirty = true;
            self.commit_edit();
            self.state_revision += 1;
        } else {
            self.desc.actions[idx].name = new_name.to_owned();
            self.dirty = true;
            self.state_revision += 1;
        }
        self.desc.actions[idx].name.clone()
    }

    pub fn set_action_type(&mut self, action_idx: i32, action_type: InputActionType) {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return;
        }
        self.checkpoint();
        let action = &mut self.desc.actions[action_idx as usize];
        action.action_type = action_type;
        if action.action_type == InputActionType::Button {
            action.vector2 = false;
        }
        self.mark_changed(false);
    }

    pub fn set_action_vector2(&mut self, action_idx: i32, vector2: bool) {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return;
        }
        self.checkpoint();
        self.desc.actions[action_idx as usize].vector2 = vector2;
        self.mark_changed(false);
    }

    pub fn set_binding_path(
        &mut self,
        action_idx: i32,
        binding_idx: i32,
        path: &str,
        coalesced: bool,
    ) {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return;
        }
        let bindings_len = self.desc.actions[action_idx as usize].bindings.len();
        if binding_idx < 0 || binding_idx as usize >= bindings_len {
            return;
        }
        if !coalesced {
            self.checkpoint();
        }
        self.desc.actions[action_idx as usize].bindings[binding_idx as usize] = path.to_owned();
        self.mark_changed(coalesced);
    }

    pub fn set_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
        idx: i32,
        path: &str,
        coalesced: bool,
    ) {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return;
        }
        let comp_len = self.desc.actions[action_idx as usize].composites.len();
        if composite_idx < 0 || composite_idx as usize >= comp_len {
            return;
        }
        let valid_idx = self.desc.actions[action_idx as usize].composites[composite_idx as usize]
            .part(part)
            .is_some_and(|v| idx >= 0 && (idx as usize) < v.len());
        if !valid_idx {
            return;
        }
        if !coalesced {
            self.checkpoint();
        }
        if let Some(vec) =
            self.desc.actions[action_idx as usize].composites[composite_idx as usize].part_mut(part)
        {
            vec[idx as usize] = path.to_owned();
        }
        self.mark_changed(coalesced);
    }

    pub fn add_composite_part_path(&mut self, action_idx: i32, composite_idx: i32, part: i32) {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return;
        }
        let comp_len = self.desc.actions[action_idx as usize].composites.len();
        if composite_idx < 0 || composite_idx as usize >= comp_len || !(0..=3).contains(&part) {
            return;
        }
        self.checkpoint();
        if let Some(vec) =
            self.desc.actions[action_idx as usize].composites[composite_idx as usize].part_mut(part)
        {
            vec.push(String::new());
        }
        self.mark_changed(false);
    }

    pub fn remove_composite_part_path(
        &mut self,
        action_idx: i32,
        composite_idx: i32,
        part: i32,
        idx: i32,
    ) {
        if action_idx < 0 || action_idx as usize >= self.desc.actions.len() {
            return;
        }
        let comp_len = self.desc.actions[action_idx as usize].composites.len();
        if composite_idx < 0 || composite_idx as usize >= comp_len {
            return;
        }
        let valid_idx = self.desc.actions[action_idx as usize].composites[composite_idx as usize]
            .part(part)
            .is_some_and(|v| idx >= 0 && (idx as usize) < v.len());
        if !valid_idx {
            return;
        }
        self.checkpoint();
        if let Some(vec) =
            self.desc.actions[action_idx as usize].composites[composite_idx as usize].part_mut(part)
        {
            vec.remove(idx as usize);
        }
        self.mark_changed(false);
    }

    pub fn set_generate_header(&mut self, enabled: bool) {
        self.checkpoint();
        if enabled {
            if self.desc.class_name.is_empty() {
                self.desc.class_name = "GameInput".to_owned();
            }
            self.desc.header = format!(
                "{}{}.h",
                self.default_generated_dir,
                to_snake_case(&self.desc.class_name)
            );
        } else {
            self.desc.header.clear();
        }
        self.mark_changed(false);
    }

    pub fn set_class_name(&mut self, class_name: &str, coalesced: bool) {
        if !coalesced {
            self.checkpoint();
        }
        self.desc.class_name = class_name.to_owned();
        self.mark_changed(coalesced);
    }

    pub fn set_header_path(&mut self, header: &str, coalesced: bool) {
        if !coalesced {
            self.checkpoint();
        }
        self.desc.header = header.to_owned();
        self.mark_changed(coalesced);
    }

    // --------------------------------------------------- UI JSON Snapshot ---

    /// Produces the exact JSON snapshot expected by `mercury-editor` (`me_input_get_state_json`
    /// / `InputActionsState`).
    pub fn to_state_json(&self, files: &[String]) -> JsonValue {
        if !self.is_open() {
            return json!({
                "open": false,
                "files": files,
            });
        }

        let actions: Vec<JsonValue> = self
            .desc
            .actions
            .iter()
            .enumerate()
            .map(|(i, a)| {
                let comps: Vec<JsonValue> = a
                    .composites
                    .iter()
                    .map(|c| {
                        json!({
                            "up": c.up,
                            "down": c.down,
                            "left": c.left,
                            "right": c.right,
                        })
                    })
                    .collect();
                json!({
                    "index": i,
                    "map": a.map,
                    "name": a.name,
                    "type": a.action_type.as_mtext_str(),
                    "vector2": a.vector2,
                    "bindings": a.bindings,
                    "composites": comps,
                    "usage": self.action_usage_snippet(i as i32),
                })
            })
            .collect();

        json!({
            "open": true,
            "path": self.path,
            "dirty": self.dirty,
            "can_undo": self.can_undo(),
            "can_redo": self.can_redo(),
            "is_project_actions": self.is_project_actions(),
            "header": self.desc.header,
            "class_name": self.desc.class_name,
            "header_errors": self.header_errors,
            "maps": self.desc.maps,
            "selected_map": self.selected_map,
            "actions": actions,
            "selection": {
                "kind": self.selection.kind.as_str(),
                "action": self.selection.action,
                "index": self.selection.index,
            },
            "known_controls": known_control_paths(),
            "files": files,
        })
    }

    /// Applies an atomic batch of `manage_input_actions` RPC operations to this in-memory
    /// document (excluding `create_file`), pushing a single undo checkpoint on success.
    pub fn apply_rpc_ops(&mut self, ops: &[JsonValue]) -> InputRpcResponse {
        if ops.len() > MAX_RPC_OPERATIONS {
            return InputRpcResponse::error(
                format!(
                    "too many operations ({}); send at most {MAX_RPC_OPERATIONS}",
                    ops.len()
                ),
                None,
            );
        }
        let mut parsed = Vec::with_capacity(ops.len());
        for (i, entry) in ops.iter().enumerate() {
            match parse_rpc_operation(entry, i) {
                Ok(op) => parsed.push(op),
                Err(fail) => {
                    let mut result = json!({
                        "error": format!("ops[{i}]: {}", fail.message),
                        "operation": i,
                    });
                    if let Some(s) = fail.suggestion {
                        result["suggestion"] = JsonValue::String(s);
                    }
                    return InputRpcResponse { ok: false, result };
                }
            }
        }
        let mut working = self.desc.clone();
        for (i, op) in parsed.iter().enumerate() {
            if let Err(fail) = apply_rpc_operation(op, &mut working) {
                let mut result = json!({
                    "error": format!("ops[{i}] ({}): {}", op.kind_name, fail.message),
                    "operation": i,
                    "applied": 0,
                });
                if let Some(s) = fail.suggestion {
                    result["suggestion"] = JsonValue::String(s);
                }
                return InputRpcResponse { ok: false, result };
            }
        }
        if !parsed.is_empty() {
            self.checkpoint();
            self.desc = working;
            let max_map = self.desc.maps.len().saturating_sub(1) as i32;
            self.selected_map = self.selected_map.clamp(0, max_map);
            self.selection = InputSelection::default();
            self.mark_changed(false);
        }
        InputRpcResponse {
            ok: true,
            result: actions_rpc_result(&self.path, &self.desc, false, &[]),
        }
    }
}

// ------------------------------------------- manage_input_actions RPC ---

/// Result of a `manage_input_actions` RPC call.
#[derive(Debug, Clone, PartialEq)]
pub struct InputRpcResponse {
    pub ok: bool,
    pub result: JsonValue,
}

impl InputRpcResponse {
    fn ok(result: JsonValue) -> Self {
        Self { ok: true, result }
    }

    fn error(message: impl Into<String>, suggestion: Option<String>) -> Self {
        let mut result = json!({ "error": message.into() });
        if let Some(s) = suggestion
            && !s.is_empty()
        {
            result["suggestion"] = JsonValue::String(s);
        }
        Self { ok: false, result }
    }
}

/// Project context passed into [`manage_input_actions_rpc`].
#[derive(Debug, Clone)]
pub struct InputProjectContext {
    pub project_root: PathBuf,
    /// Current `[input] actions` res:// path from `.mproj` (empty if unset).
    pub input_actions_path: String,
    /// Default `.minput` path (e.g. `res://Content/Input/actions.minput`).
    pub default_input_actions: String,
    /// Default `.minput` directory (e.g. `Content/Input`).
    pub input_dir: String,
    /// Default generated header path (e.g. `res://Source/Generated/game_input.h`).
    pub default_input_header: String,
    /// Optional currently-open InputActionsDoc path (for `"warning": "reopen the Input Actions window"`).
    pub open_window_path: Option<String>,
}

impl InputProjectContext {
    /// Creates a standard v2 layout context rooted at `project_root`.
    pub fn v2(project_root: impl Into<PathBuf>, input_actions_path: impl Into<String>) -> Self {
        Self {
            project_root: project_root.into(),
            input_actions_path: input_actions_path.into(),
            default_input_actions: DEFAULT_INPUT_ACTIONS_V2.to_owned(),
            input_dir: "Content/Input".to_owned(),
            default_input_header: DEFAULT_INPUT_HEADER_V2.to_owned(),
            open_window_path: None,
        }
    }
}

#[derive(Debug, Clone)]
struct RpcFailure {
    message: String,
    suggestion: Option<String>,
}

impl RpcFailure {
    fn new(message: impl Into<String>, suggestion: Option<String>) -> Self {
        Self {
            message: message.into(),
            suggestion: suggestion.filter(|s| !s.is_empty()),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum RpcOpKind {
    CreateFile,
    AddMap,
    RemoveMap,
    AddAction,
    RemoveAction,
    AddBinding,
    RemoveBinding,
    AddComposite,
    SetHeader,
}

const INPUT_OP_KINDS: &[&str] = &[
    "create_file",
    "add_map",
    "remove_map",
    "add_action",
    "remove_action",
    "add_binding",
    "remove_binding",
    "add_composite",
    "set_header",
];

const ACTION_TYPES: &[&str] = &["button", "value", "pass_through"];

#[derive(Debug, Clone)]
struct RpcOperation {
    kind: RpcOpKind,
    kind_name: String,
    path: String,
    map: String,
    name: String,
    action_type: String,
    header: String,
    class_name: String,
    vector2: bool,
    up: Vec<String>,
    down: Vec<String>,
    left: Vec<String>,
    right: Vec<String>,
}

fn op_allowed_fields(kind: RpcOpKind) -> &'static [&'static str] {
    match kind {
        RpcOpKind::CreateFile => &["op", "path"],
        RpcOpKind::AddMap | RpcOpKind::RemoveMap => &["op", "map"],
        RpcOpKind::RemoveAction => &["op", "map", "name"],
        RpcOpKind::AddAction => &["op", "map", "name", "type", "vector2"],
        RpcOpKind::AddBinding | RpcOpKind::RemoveBinding => &["op", "map", "name", "path"],
        RpcOpKind::AddComposite => &["op", "map", "name", "up", "down", "left", "right"],
        RpcOpKind::SetHeader => &["op", "header", "class_name"],
    }
}

fn check_json_keys(
    obj: &serde_json::Map<String, JsonValue>,
    allowed: &[&str],
    what: &str,
) -> Result<(), RpcFailure> {
    for key in obj.keys() {
        if allowed.contains(&key.as_str()) {
            continue;
        }
        let candidates: Vec<String> = allowed.iter().map(|s| (*s).to_owned()).collect();
        let best = closest_match(key, &candidates);
        let list = allowed.join(", ");
        return Err(RpcFailure::new(
            format!(
                "unknown field \"{key}\" in {what}{}; the fields are: {list}",
                did_you_mean(&best)
            ),
            best,
        ));
    }
    Ok(())
}

fn string_field(
    obj: &serde_json::Map<String, JsonValue>,
    key: &str,
) -> Result<String, RpcFailure> {
    let Some(val) = obj.get(key) else {
        return Err(RpcFailure::new(format!("missing \"{key}\""), None));
    };
    let Some(s) = val.as_str() else {
        return Err(RpcFailure::new(format!("\"{key}\" must be a string"), None));
    };
    if s.is_empty() {
        return Err(RpcFailure::new(
            format!("\"{key}\" must not be empty"),
            None,
        ));
    }
    Ok(s.to_owned())
}

fn optional_bool_field(
    obj: &serde_json::Map<String, JsonValue>,
    key: &str,
    fallback: bool,
) -> Result<bool, RpcFailure> {
    let Some(val) = obj.get(key) else {
        return Ok(fallback);
    };
    if val.is_null() {
        return Ok(fallback);
    }
    val.as_bool()
        .ok_or_else(|| RpcFailure::new(format!("\"{key}\" must be true or false"), None))
}

fn string_array_field(
    obj: &serde_json::Map<String, JsonValue>,
    key: &str,
) -> Result<Vec<String>, RpcFailure> {
    let Some(val) = obj.get(key) else {
        return Err(RpcFailure::new(format!("missing \"{key}\""), None));
    };
    let Some(arr) = val.as_array() else {
        return Err(RpcFailure::new(
            format!("\"{key}\" must be an array of strings"),
            None,
        ));
    };
    let mut out = Vec::with_capacity(arr.len());
    for item in arr {
        let Some(s) = item.as_str() else {
            return Err(RpcFailure::new(
                format!("\"{key}\" must be an array of strings"),
                None,
            ));
        };
        out.push(s.to_owned());
    }
    Ok(out)
}

fn parse_rpc_operation(entry: &JsonValue, index: usize) -> Result<RpcOperation, RpcFailure> {
    let where_str = format!("ops[{index}]");
    let Some(obj) = entry.as_object() else {
        return Err(RpcFailure::new("must be an object", None));
    };
    let kind_name = string_field(obj, "op")?;
    let kind = match kind_name.as_str() {
        "create_file" => RpcOpKind::CreateFile,
        "add_map" => RpcOpKind::AddMap,
        "remove_map" => RpcOpKind::RemoveMap,
        "add_action" => RpcOpKind::AddAction,
        "remove_action" => RpcOpKind::RemoveAction,
        "add_binding" => RpcOpKind::AddBinding,
        "remove_binding" => RpcOpKind::RemoveBinding,
        "add_composite" => RpcOpKind::AddComposite,
        "set_header" => RpcOpKind::SetHeader,
        _ => {
            let candidates: Vec<String> = INPUT_OP_KINDS.iter().map(|s| (*s).to_owned()).collect();
            let best = closest_match(&kind_name, &candidates);
            return Err(RpcFailure::new(
                format!("unknown op \"{kind_name}\"{}", did_you_mean(&best)),
                best,
            ));
        }
    };
    check_json_keys(obj, op_allowed_fields(kind), &where_str)?;

    let mut op = RpcOperation {
        kind,
        kind_name,
        path: String::new(),
        map: String::new(),
        name: String::new(),
        action_type: String::new(),
        header: String::new(),
        class_name: String::new(),
        vector2: false,
        up: Vec::new(),
        down: Vec::new(),
        left: Vec::new(),
        right: Vec::new(),
    };

    match kind {
        RpcOpKind::CreateFile => {
            if let Some(val) = obj.get("path")
                && !val.is_null()
            {
                let Some(s) = val.as_str() else {
                    return Err(RpcFailure::new("\"path\" must be a string", None));
                };
                if s.is_empty() {
                    return Err(RpcFailure::new("\"path\" must not be empty", None));
                }
                op.path = s.to_owned();
            }
        }
        RpcOpKind::AddMap | RpcOpKind::RemoveMap => {
            op.map = string_field(obj, "map")?;
        }
        RpcOpKind::RemoveAction => {
            op.map = string_field(obj, "map")?;
            op.name = string_field(obj, "name")?;
        }
        RpcOpKind::AddAction => {
            op.map = string_field(obj, "map")?;
            op.name = string_field(obj, "name")?;
            op.action_type = string_field(obj, "type")?;
            if InputActionType::from_rpc_str(&op.action_type).is_none() {
                let candidates: Vec<String> =
                    ACTION_TYPES.iter().map(|s| (*s).to_owned()).collect();
                let best = closest_match(&op.action_type, &candidates);
                return Err(RpcFailure::new(
                    format!(
                        "unknown action type \"{}\"{}",
                        op.action_type,
                        did_you_mean(&best)
                    ),
                    best,
                ));
            }
            op.vector2 = optional_bool_field(obj, "vector2", false)?;
        }
        RpcOpKind::AddBinding | RpcOpKind::RemoveBinding => {
            op.map = string_field(obj, "map")?;
            op.name = string_field(obj, "name")?;
            op.path = string_field(obj, "path")?;
            if kind == RpcOpKind::AddBinding
                && let Err((msg, best)) = validate_control_path(&op.path)
            {
                return Err(RpcFailure::new(msg, best));
            }
        }
        RpcOpKind::AddComposite => {
            op.map = string_field(obj, "map")?;
            op.name = string_field(obj, "name")?;
            for (key, dst) in [
                ("up", &mut op.up),
                ("down", &mut op.down),
                ("left", &mut op.left),
                ("right", &mut op.right),
            ] {
                *dst = string_array_field(obj, key)?;
                for p in dst.iter() {
                    if let Err((msg, best)) = validate_control_path(p) {
                        return Err(RpcFailure::new(format!("{key}: {msg}"), best));
                    }
                }
            }
        }
        RpcOpKind::SetHeader => {
            op.header = string_field(obj, "header")?;
            op.class_name = string_field(obj, "class_name")?;
            if !op.header.starts_with("res://")
                || (!op.header.ends_with(".h") && !op.header.ends_with(".hpp"))
            {
                return Err(RpcFailure::new(
                    "header must be a res:// path to a .h or .hpp file",
                    None,
                ));
            }
            if !is_valid_cpp_identifier(&op.class_name) {
                return Err(RpcFailure::new(
                    format!("invalid class name \"{}\"", op.class_name),
                    None,
                ));
            }
        }
    }
    Ok(op)
}

fn find_map_rpc(desc: &InputActionsDesc, map: &str) -> Result<usize, RpcFailure> {
    if let Some(idx) = desc.maps.iter().position(|m| m == map) {
        return Ok(idx);
    }
    let best = closest_match(map, &desc.maps);
    Err(RpcFailure::new(
        format!("unknown map \"{map}\"{}", did_you_mean(&best)),
        best,
    ))
}

fn find_action_rpc(desc: &InputActionsDesc, map: &str, name: &str) -> Result<usize, RpcFailure> {
    find_map_rpc(desc, map)?;
    if let Some(idx) = desc
        .actions
        .iter()
        .position(|a| a.map == map && a.name == name)
    {
        return Ok(idx);
    }
    let names: Vec<String> = desc
        .actions
        .iter()
        .filter(|a| a.map == map)
        .map(|a| a.name.clone())
        .collect();
    let best = closest_match(name, &names);
    Err(RpcFailure::new(
        format!("unknown action \"{map}/{name}\"{}", did_you_mean(&best)),
        best,
    ))
}

fn apply_rpc_operation(op: &RpcOperation, desc: &mut InputActionsDesc) -> Result<(), RpcFailure> {
    match op.kind {
        RpcOpKind::CreateFile => Err(RpcFailure::new(
            "create_file must be the first operation",
            None,
        )),
        RpcOpKind::AddMap => {
            if desc.maps.iter().any(|m| m == &op.map) {
                return Err(RpcFailure::new(
                    format!("map \"{}\" already exists", op.map),
                    None,
                ));
            }
            desc.maps.push(op.map.clone());
            Ok(())
        }
        RpcOpKind::RemoveMap => {
            let idx = find_map_rpc(desc, &op.map)?;
            desc.actions.retain(|a| a.map != op.map);
            desc.maps.remove(idx);
            Ok(())
        }
        RpcOpKind::AddAction => {
            find_map_rpc(desc, &op.map)?;
            if desc
                .actions
                .iter()
                .any(|a| a.map == op.map && a.name == op.name)
            {
                return Err(RpcFailure::new(
                    format!("action \"{}/{}\" already exists", op.map, op.name),
                    None,
                ));
            }
            desc.actions.push(InputActionDesc {
                map: op.map.clone(),
                name: op.name.clone(),
                action_type: InputActionType::from_rpc_str(&op.action_type)
                    .unwrap_or(InputActionType::Button),
                vector2: op.vector2,
                bindings: Vec::new(),
                composites: Vec::new(),
            });
            Ok(())
        }
        RpcOpKind::RemoveAction => {
            let idx = find_action_rpc(desc, &op.map, &op.name)?;
            desc.actions.remove(idx);
            Ok(())
        }
        RpcOpKind::AddBinding => {
            let idx = find_action_rpc(desc, &op.map, &op.name)?;
            let bindings = &mut desc.actions[idx].bindings;
            if bindings.iter().any(|b| b == &op.path) {
                return Err(RpcFailure::new(
                    format!(
                        "binding \"{}\" already exists on \"{}/{}\"",
                        op.path, op.map, op.name
                    ),
                    None,
                ));
            }
            bindings.push(op.path.clone());
            Ok(())
        }
        RpcOpKind::RemoveBinding => {
            let idx = find_action_rpc(desc, &op.map, &op.name)?;
            let bindings = &mut desc.actions[idx].bindings;
            if let Some(pos) = bindings.iter().position(|b| b == &op.path) {
                bindings.remove(pos);
                Ok(())
            } else {
                let best = closest_match(&op.path, bindings);
                Err(RpcFailure::new(
                    format!(
                        "binding \"{}\" does not exist on \"{}/{}\"{}",
                        op.path,
                        op.map,
                        op.name,
                        did_you_mean(&best)
                    ),
                    best,
                ))
            }
        }
        RpcOpKind::AddComposite => {
            let idx = find_action_rpc(desc, &op.map, &op.name)?;
            let composite = Composite2D {
                up: op.up.clone(),
                down: op.down.clone(),
                left: op.left.clone(),
                right: op.right.clone(),
            };
            let composites = &mut desc.actions[idx].composites;
            if composites.iter().any(|c| c == &composite) {
                return Err(RpcFailure::new(
                    format!(
                        "that composite already exists on \"{}/{}\"",
                        op.map, op.name
                    ),
                    None,
                ));
            }
            composites.push(composite);
            Ok(())
        }
        RpcOpKind::SetHeader => {
            desc.header = op.header.clone();
            desc.class_name = op.class_name.clone();
            Ok(())
        }
    }
}

fn compact_actions_json(desc: &InputActionsDesc) -> JsonValue {
    let actions: Vec<JsonValue> = desc
        .actions
        .iter()
        .map(|action| {
            let mut entry = json!({
                "map": action.map,
                "name": action.name,
                "type": action.action_type.as_rpc_str(),
                "bindings": action.bindings,
            });
            if action.vector2 {
                entry["vector2"] = JsonValue::Bool(true);
            }
            if !action.composites.is_empty() {
                let comps: Vec<JsonValue> = action
                    .composites
                    .iter()
                    .map(|c| {
                        json!({
                            "up": c.up,
                            "down": c.down,
                            "left": c.left,
                            "right": c.right,
                        })
                    })
                    .collect();
                entry["composites"] = JsonValue::Array(comps);
            }
            entry
        })
        .collect();
    JsonValue::Array(actions)
}

fn actions_rpc_result(
    path: &str,
    desc: &InputActionsDesc,
    header_written: bool,
    header_errors: &[String],
) -> JsonValue {
    json!({
        "path": path,
        "maps": desc.maps,
        "actions": compact_actions_json(desc),
        "header": desc.header,
        "class_name": desc.class_name,
        "header_written": header_written,
        "header_errors": header_errors,
    })
}

fn choose_actions_path(ctx: &InputProjectContext) -> Option<String> {
    if let Some(abs) = resolve_res_path(&ctx.project_root, &ctx.default_input_actions)
        && !abs.exists()
    {
        return Some(ctx.default_input_actions.clone());
    }
    let dir = ctx.input_dir.trim_matches('/');
    for i in 2..10_000 {
        let candidate = if dir.is_empty() {
            format!("res://actions{i}.minput")
        } else {
            format!("res://{dir}/actions{i}.minput")
        };
        if let Some(abs) = resolve_res_path(&ctx.project_root, &candidate)
            && !abs.exists()
        {
            return Some(candidate);
        }
    }
    None
}

/// Full pure-Rust implementation of the `manage_input_actions` RPC tool.
///
/// Mirrors `ManageInputActions` in `editor/rpc/tools/authoring_project.cc`.
/// When `create_file` runs, `ctx.input_actions_path` is updated to the newly created `res://` path
/// so the caller (`mercury-rpc`) can persist it into `.mproj`.
pub fn manage_input_actions_rpc(
    ctx: &mut InputProjectContext,
    args: &JsonValue,
) -> InputRpcResponse {
    let Some(obj) = args.as_object() else {
        return InputRpcResponse::error("arguments must be an object", None);
    };
    if let Err(fail) = check_json_keys(obj, &["ops"], "the arguments") {
        return InputRpcResponse::error(fail.message, fail.suggestion);
    }

    let mut ops = Vec::new();
    if let Some(ops_val) = obj.get("ops")
        && !ops_val.is_null()
    {
        let Some(list) = ops_val.as_array() else {
            return InputRpcResponse::error("\"ops\" must be an array of operations", None);
        };
        if list.len() > MAX_RPC_OPERATIONS {
            return InputRpcResponse::error(
                format!(
                    "too many operations ({}); send at most {MAX_RPC_OPERATIONS}",
                    list.len()
                ),
                None,
            );
        }
        for (i, item) in list.iter().enumerate() {
            match parse_rpc_operation(item, i) {
                Ok(op) => ops.push(op),
                Err(fail) => {
                    let mut result = json!({
                        "error": format!("ops[{i}]: {}", fail.message),
                        "operation": i,
                    });
                    if let Some(s) = fail.suggestion {
                        result["suggestion"] = JsonValue::String(s);
                    }
                    return InputRpcResponse { ok: false, result };
                }
            }
        }
    }

    let creating = ops
        .first()
        .is_some_and(|op| op.kind == RpcOpKind::CreateFile);
    if creating && ops[1..].iter().any(|op| op.kind == RpcOpKind::CreateFile) {
        return InputRpcResponse::error("create_file may appear only once", None);
    }
    if !creating && ops.iter().any(|op| op.kind == RpcOpKind::CreateFile) {
        return InputRpcResponse::error("create_file must be the first operation", None);
    }

    let mut res_path = ctx.input_actions_path.clone();
    if creating {
        if !res_path.is_empty() {
            return InputRpcResponse::error(
                format!("the project already has input actions at {res_path}"),
                None,
            );
        }
        if !ops[0].path.is_empty() {
            let p = &ops[0].path;
            if !p.starts_with("res://")
                || !p.ends_with(INPUT_ACTIONS_EXTENSION)
                || resolve_res_path(&ctx.project_root, p).is_none()
            {
                return InputRpcResponse::error(
                    "create_file path must be a res:// path ending in .minput inside the project",
                    None,
                );
            }
            res_path = p.clone();
        } else {
            let Some(chosen) = choose_actions_path(ctx) else {
                return InputRpcResponse::error(
                    "could not find an unused input actions filename",
                    None,
                );
            };
            res_path = chosen;
        }
        if let Some(abs) = resolve_res_path(&ctx.project_root, &res_path)
            && abs.exists()
        {
            return InputRpcResponse::error(
                format!("{res_path} already exists; refusing to overwrite it"),
                None,
            );
        }
    } else if res_path.is_empty() {
        return InputRpcResponse::error(
            "the project has no input actions file; use ops [{\"op\": \"create_file\"}] first",
            None,
        );
    }

    let Some(file) = resolve_res_path(&ctx.project_root, &res_path) else {
        return InputRpcResponse::error(
            format!("path escapes the project root: {res_path}"),
            None,
        );
    };

    let base_desc = if creating {
        InputActionsDesc::default_template(&ctx.default_input_header)
    } else {
        let Ok(text) = fs::read_to_string(&file) else {
            return InputRpcResponse::error(format!("could not read {res_path}"), None);
        };
        match parse_input_actions(&text) {
            Ok((d, _)) => d,
            Err(e) => return InputRpcResponse::error(e.to_string(), None),
        }
    };

    let mut working = base_desc;
    let first = usize::from(creating);
    for (i, op) in ops.iter().enumerate().skip(first) {
        if let Err(fail) = apply_rpc_operation(op, &mut working) {
            let mut result = json!({
                "error": format!("ops[{i}] ({}): {}", op.kind_name, fail.message),
                "operation": i,
                "applied": 0,
            });
            if let Some(s) = fail.suggestion {
                result["suggestion"] = JsonValue::String(s);
            }
            return InputRpcResponse { ok: false, result };
        }
    }

    if ops.is_empty() {
        return InputRpcResponse::ok(actions_rpc_result(&res_path, &working, false, &[]));
    }

    if save_input_actions(&file, &working).is_err() {
        return InputRpcResponse::error(format!("could not write {res_path}"), None);
    }
    if creating {
        ctx.input_actions_path = res_path.clone();
    }

    let stored = match fs::read_to_string(&file) {
        Ok(saved_text) => match parse_input_actions(&saved_text) {
            Ok((d, _)) => d,
            Err(e) => {
                return InputRpcResponse::error(
                    format!("wrote {res_path} but it does not parse again: {e}"),
                    None,
                );
            }
        },
        Err(_) => {
            return InputRpcResponse::error(
                format!("wrote {res_path} but it does not parse again: unreadable"),
                None,
            );
        }
    };

    let header = write_input_actions_header(&ctx.project_root, &working, &res_path);
    let mut result = actions_rpc_result(&res_path, &stored, header.written, &header.errors);
    if !header.errors.is_empty() {
        result["error"] = JsonValue::String(
            "the input actions were saved, but the generated header was not written; fix the reported name collisions"
                .to_owned(),
        );
        return InputRpcResponse { ok: false, result };
    }
    if ctx
        .open_window_path
        .as_deref()
        .is_some_and(|p| p == res_path)
    {
        result["warning"] = JsonValue::String("reopen the Input Actions window".to_owned());
    }
    InputRpcResponse::ok(result)
}

// ------------------------------------------------ Typo Suggestions Helper ---

fn edit_distance(a: &str, b: &str) -> usize {
    let a: Vec<char> = a.chars().map(|c| c.to_ascii_lowercase()).collect();
    let b: Vec<char> = b.chars().map(|c| c.to_ascii_lowercase()).collect();
    let m = a.len();
    let n = b.len();
    let mut prev: Vec<usize> = (0..=n).collect();
    let mut curr = vec![0; n + 1];
    for i in 1..=m {
        curr[0] = i;
        for j in 1..=n {
            let cost = usize::from(a[i - 1] != b[j - 1]);
            curr[j] = (prev[j] + 1)
                .min(curr[j - 1] + 1)
                .min(prev[j - 1] + cost);
        }
        std::mem::swap(&mut prev, &mut curr);
    }
    prev[n]
}

fn closest_match(word: &str, candidates: &[String]) -> Option<String> {
    if word.is_empty() || candidates.is_empty() {
        return None;
    }
    let max_dist = (word.len() / 2).max(2);
    let mut best: Option<(&str, usize)> = None;
    for cand in candidates {
        let d = edit_distance(word, cand);
        if d <= max_dist && best.is_none_or(|(_, bd)| d < bd) {
            best = Some((cand.as_str(), d));
        }
    }
    best.map(|(s, _)| s.to_owned())
}

fn did_you_mean(suggestion: &Option<String>) -> String {
    match suggestion {
        Some(s) if !s.is_empty() => format!(" (did you mean \"{s}\"?)"),
        _ => String::new(),
    }
}
