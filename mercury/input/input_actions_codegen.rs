// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * input_actions_codegen.rs
 *
 * Unity's "Generate C# Class" for .minput files: a C++ header struct with one
 * typed member and constexpr path per action, so scripts name actions with a
 * compile-time symbol and a renamed or deleted action fails to compile instead
 * of returning null.
 *
 *   GameInput input(*GetInputActions());
 *   if (input.Player.Jump->WasPressedThisFrame()) Jump();
 */

use std::collections::{HashMap, HashSet};
use std::fmt::Write;

#[cxx::bridge(namespace = "Mercury")]
mod ffi {
    unsafe extern "C++" {
        include!("input/input_actions.h");

        type InputActionDesc;
        type InputActionsDesc;

        fn GetMap(self: &InputActionDesc) -> &CxxString;
        fn GetName(self: &InputActionDesc) -> &CxxString;

        fn GetMaps(self: &InputActionsDesc) -> &CxxVector<CxxString>;
        fn GetActions(self: &InputActionsDesc) -> &CxxVector<InputActionDesc>;
    }

    struct InputActionsSource {
        source: String,
        errors: Vec<String>,
    }

    extern "Rust" {
        #[cxx_name = "InputActionIdentifier"]
        fn input_action_identifier(name: &str) -> String;

        #[cxx_name = "GenerateInputActionsCpp"]
        fn generate_input_actions_cpp(
            desc: &InputActionsDesc,
            class_name: &str,
            source_path: &str,
        ) -> InputActionsSource;
    }
}

fn input_action_identifier(name: &str) -> String {
    let mut out = String::with_capacity(name.len());
    let mut upper = true;
    for &b in name.as_bytes() {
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

// Keeps an arbitrary path from terminating a generated '//' comment and
// injecting C++ declarations after it.
fn sanitize_comment(text: &str) -> String {
    text.chars()
        .map(|ch| if ch.is_control() { ' ' } else { ch })
        .collect()
}

fn quote(text: &str) -> String {
    let mut out = String::with_capacity(text.len() + 2);
    out.push('"');
    for ch in text.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if c.is_control() => {
                for b in c.encode_utf8(&mut [0; 4]).as_bytes() {
                    let _ = write!(out, "\\{:03o}", b);
                }
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn generate_input_actions_cpp(
    desc: &ffi::InputActionsDesc,
    class_name: &str,
    source_path: &str,
) -> ffi::InputActionsSource {
    let mut errors = Vec::new();
    let type_name = input_action_identifier(class_name);
    let source_path = sanitize_comment(source_path);

    // Map identifier -> its actions in map order.
    let mut maps: Vec<(String, Vec<&ffi::InputActionDesc>)> = Vec::new();
    let mut map_names: HashMap<String, String> = HashMap::new();
    for map_cxx in desc.GetMaps() {
        let map = map_cxx.to_string_lossy();
        let id = input_action_identifier(&map);
        if id == type_name {
            errors.push(format!(
                "map \"{map}\" collides with class name {type_name}"
            ));
            continue;
        }
        if let Some(existing) = map_names.get(&id) {
            errors.push(format!("maps \"{existing}\" and \"{map}\" are both {id}"));
            continue;
        }
        map_names.insert(id.clone(), map.into_owned());
        maps.push((id, Vec::new()));
    }

    for action in desc.GetActions() {
        let action_map = action.GetMap().to_string_lossy();
        let id = input_action_identifier(&action_map);
        for (map_id, actions) in &mut maps {
            if *map_id == id && map_names[map_id] == action_map {
                actions.push(action);
            }
        }
    }

    let mut unique_actions: Vec<(&str, Vec<(String, String)>)> = Vec::with_capacity(maps.len());
    for (map_id, actions) in &maps {
        let mut action_ids = HashSet::new();
        let mut entries = Vec::new();
        for action in actions {
            let action_map = action.GetMap().to_string_lossy();
            let action_name = action.GetName().to_string_lossy();
            let id = input_action_identifier(&action_name);
            if id == "Enable" || id == "Disable" {
                errors.push(format!("action \"{action_name}\" in \"{action_map}\" collides with generated {id}() method"));
                continue;
            }
            if !action_ids.insert(id.clone()) {
                errors.push(format!("two actions in \"{action_map}\" are both {id}"));
                continue;
            }
            let full_name = if action_map.is_empty() {
                action_name.into_owned()
            } else {
                format!("{action_map}/{action_name}")
            };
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
    let _ = writeln!(
        s,
        "// Generated by Mercury from {source_path}. Do not edit."
    );
    s.push_str("#pragma once\n\n");
    s.push_str("#include <string_view>\n\n");
    s.push_str("#include \"input/input_actions.h\"\n\n");
    let _ = writeln!(s, "struct {type_name} {{");

    for (map_id, entries) in &unique_actions {
        let _ = writeln!(s, "  struct {map_id}Actions {{");
        for (action_id, _) in entries {
            let _ = writeln!(s, "    Mercury::InputAction* {action_id};");
        }
        let quoted_map = quote(&map_names[*map_id]);
        s.push('\n');
        let _ = writeln!(
            s,
            "    void Enable(Mercury::InputActionAsset& asset) const {{\n      asset.EnableMap({quoted_map});\n    }}"
        );
        let _ = writeln!(
            s,
            "    void Disable(Mercury::InputActionAsset& asset) const {{\n      asset.DisableMap({quoted_map});\n    }}"
        );
        let _ = writeln!(s, "  }} {map_id};\n");
    }

    let mut wrote_constexpr = false;
    for (map_id, entries) in &unique_actions {
        for (action_id, full_name) in entries {
            let quoted_full = quote(full_name);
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
        let _ = write!(
            s,
            "  explicit {type_name}(Mercury::InputActionAsset& asset)"
        );
        for (idx, (map_id, entries)) in unique_actions.iter().enumerate() {
            s.push_str(if idx == 0 {
                "\n      : "
            } else {
                ",\n        "
            });
            let _ = write!(s, "{map_id}{{");
            for (action_idx, (_, full_name)) in entries.iter().enumerate() {
                if action_idx > 0 {
                    s.push_str(", ");
                }
                let quoted_full = quote(full_name);
                let _ = write!(s, "asset.Find({quoted_full})");
            }
            s.push('}');
        }
        s.push_str(" {}\n");
    }
    let _ = writeln!(s, "}};");

    ffi::InputActionsSource { source: s, errors }
}
