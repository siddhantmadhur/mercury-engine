// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::path::Path;

use flatbuffers::FlatBufferBuilder;
use mercury_fbs::{
    CookedComposite2D, CookedComposite2DArgs, CookedInputAction, CookedInputActionArgs,
    CookedInputActions, CookedInputActionsArgs, InputActionType,
    cooked_input_actions_buffer_has_identifier, finish_cooked_input_actions_buffer,
    root_as_cooked_input_actions,
};
use mercury_mtext::{KeySpec, Value, accept_misplaced_keys};

use crate::error::{CookError, Result};

const MINPUT_SPEC: KeySpec<'static> = KeySpec {
    tag: "minput",
    attributes: &["format", "editor_version", "header", "class"],
    properties: &[],
    open_properties: false,
};

const MAP_SPEC: KeySpec<'static> = KeySpec {
    tag: "map",
    attributes: &["name"],
    properties: &[],
    open_properties: false,
};

const ACTION_SPEC: KeySpec<'static> = KeySpec {
    tag: "action",
    attributes: &["name", "type", "control"],
    properties: &["bindings", "composites"],
    open_properties: false,
};

fn extract_strings(value: Option<&Value>) -> Vec<String> {
    let Some(val) = value else {
        return Vec::new();
    };
    match val {
        Value::String(s) => vec![s.clone()],
        Value::Array(arr) => arr
            .iter()
            .filter_map(|v| v.as_str().map(str::to_owned))
            .collect(),
        _ => Vec::new(),
    }
}

struct Composite2D {
    up: Vec<String>,
    down: Vec<String>,
    left: Vec<String>,
    right: Vec<String>,
}

struct ParsedAction {
    map_name: String,
    name: String,
    action_type: InputActionType,
    vector2: bool,
    bindings: Vec<String>,
    composites: Vec<Composite2D>,
}

/// Cooks a `.minput` source string into a verified `CookedInputActions` (`"MINP"`) FlatBuffers binary.
pub fn cook_input_actions(source: &str, source_path: &Path) -> Result<Vec<u8>> {
    let mut doc = mercury_mtext::parse(source).map_err(|e| CookError::MtextParse {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    for section in &mut doc.sections {
        let spec = match section.tag.as_str() {
            "minput" => Some(&MINPUT_SPEC),
            "map" => Some(&MAP_SPEC),
            "action" => Some(&ACTION_SPEC),
            _ => None,
        };
        if let Some(spec) = spec {
            accept_misplaced_keys(section, spec);
        }
    }

    let mut format_version = 2u32;
    let mut header_str = String::new();
    let mut class_name = String::new();
    let mut maps: Vec<String> = Vec::new();
    let mut actions: Vec<ParsedAction> = Vec::new();

    let mut add_map = |map: &str| {
        if !maps.iter().any(|m| m == map) {
            maps.push(map.to_owned());
        }
    };

    for section in &doc.sections {
        match section.tag.as_str() {
            "minput" => {
                format_version = section.attributes.get_int("format", 2).max(1) as u32;
                header_str = section.attributes.get_string("header", "");
                class_name = section.attributes.get_string("class", "");
            }
            "map" => {
                let m = section.attributes.get_string("name", "");
                add_map(&m);
            }
            "action" => {
                let full = section.attributes.get_string("name", "");
                let (map_name, name) = match full.find('/') {
                    Some(idx) => (full[..idx].to_owned(), full[idx + 1..].to_owned()),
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
                if let Some(Value::Array(list)) = section.properties.get("composites") {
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
                add_map(&map_name);
                actions.push(ParsedAction {
                    map_name,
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

    let mut fbb = FlatBufferBuilder::with_capacity(512);
    let maps_vec = (!maps.is_empty()).then(|| {
        let v: Vec<_> = maps.iter().map(|s| fbb.create_string(s)).collect();
        fbb.create_vector(&v)
    });

    let mut fbs_actions = Vec::with_capacity(actions.len());
    for action in &actions {
        let map_name = fbb.create_string(&action.map_name);
        let name = fbb.create_string(&action.name);
        let bindings = (!action.bindings.is_empty()).then(|| {
            let v: Vec<_> = action
                .bindings
                .iter()
                .map(|s| fbb.create_string(s))
                .collect();
            fbb.create_vector(&v)
        });
        let composites = (!action.composites.is_empty()).then(|| {
            let mut comps = Vec::with_capacity(action.composites.len());
            for c in &action.composites {
                let up = (!c.up.is_empty()).then(|| {
                    let v: Vec<_> = c.up.iter().map(|s| fbb.create_string(s)).collect();
                    fbb.create_vector(&v)
                });
                let down = (!c.down.is_empty()).then(|| {
                    let v: Vec<_> = c.down.iter().map(|s| fbb.create_string(s)).collect();
                    fbb.create_vector(&v)
                });
                let left = (!c.left.is_empty()).then(|| {
                    let v: Vec<_> = c.left.iter().map(|s| fbb.create_string(s)).collect();
                    fbb.create_vector(&v)
                });
                let right = (!c.right.is_empty()).then(|| {
                    let v: Vec<_> = c.right.iter().map(|s| fbb.create_string(s)).collect();
                    fbb.create_vector(&v)
                });
                comps.push(CookedComposite2D::create(
                    &mut fbb,
                    &CookedComposite2DArgs {
                        up,
                        down,
                        left,
                        right,
                    },
                ));
            }
            fbb.create_vector(&comps)
        });
        fbs_actions.push(CookedInputAction::create(
            &mut fbb,
            &CookedInputActionArgs {
                map_name: Some(map_name),
                name: Some(name),
                action_type: action.action_type,
                vector2: action.vector2,
                bindings,
                composites,
            },
        ));
    }
    let actions_vec = (!fbs_actions.is_empty()).then(|| fbb.create_vector(&fbs_actions));
    let header_off = (!header_str.is_empty()).then(|| fbb.create_string(&header_str));
    let class_off = (!class_name.is_empty()).then(|| fbb.create_string(&class_name));

    let root = CookedInputActions::create(
        &mut fbb,
        &CookedInputActionsArgs {
            format_version,
            maps: maps_vec,
            actions: actions_vec,
            header: header_off,
            class_name: class_off,
        },
    );
    finish_cooked_input_actions_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_input_actions_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "minput",
            path: source_path.to_path_buf(),
            message: "missing MINP file identifier".to_owned(),
        });
    }
    root_as_cooked_input_actions(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "minput",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(bytes)
}
