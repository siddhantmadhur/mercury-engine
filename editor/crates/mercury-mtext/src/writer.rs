// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::fmt::Write as _;

use crate::{CURRENT_FORMAT, DEFAULT_EDITOR_VERSION, Document, Property, PropertyList, Section, Value};

/// Formats a float value matching C++ `Mercury::mtext::FormatFloat`:
/// - `inf` / `-inf` for infinities, `"0.0"` for NaN and `-0.0`
/// - Values representable exactly as `f32` are formatted at `f32` shortest precision
///   (so `0.45_f32 as f64` writes `"0.45"`, not `"0.44999998807907104"`)
/// - Always keeps a decimal point (or exponent/inf) so the literal reads back as a TOML float.
fn format_number(value: f64) -> String {
    if value.is_infinite() {
        return if value.is_sign_positive() {
            "inf".to_owned()
        } else {
            "-inf".to_owned()
        };
    }
    if value.is_nan() {
        return "0.0".to_owned();
    }
    let value = if value == 0.0 { 0.0 } else { value };
    let as_float = value as f32;
    if f64::from(as_float) == value {
        format_shortest_f32(as_float)
    } else {
        format_shortest_f64(value)
    }
}

fn format_shortest_f32(value: f32) -> String {
    let abs = value.abs();
    // Match C++ std::to_chars general format switching to scientific notation for very large/small magnitudes.
    if abs != 0.0 && !(1e-4..1e7).contains(&abs) {
        let s = format!("{value:e}");
        // Rust uses `1e20`, `1e-5`; both are valid TOML floats.
        s
    } else {
        format!("{value}")
    }
}

fn format_shortest_f64(value: f64) -> String {
    let abs = value.abs();
    if abs != 0.0 && !(1e-4..1e15).contains(&abs) {
        format!("{value:e}")
    } else {
        format!("{value}")
    }
}

fn format_float(value: f64) -> String {
    let mut text = format_number(value);
    if !text.contains(['.', 'e', 'E', 'i', 'n', 'f']) {
        text.push_str(".0");
    }
    text
}

fn toml_quote(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\u{0008}' => out.push_str("\\b"),
            '\t' => out.push_str("\\t"),
            '\n' => out.push_str("\\n"),
            '\u{000C}' => out.push_str("\\f"),
            '\r' => out.push_str("\\r"),
            c if (c as u32) < 0x20 || (c as u32) == 0x7f => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn is_bare_key(key: &str) -> bool {
    !key.is_empty()
        && key
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
}

fn toml_key(key: &str) -> String {
    if is_bare_key(key) {
        key.to_owned()
    } else {
        toml_quote(key)
    }
}

/// Formats a single [`Value`] in canonical `mtext` TOML format 2 syntax.
pub fn write_value(value: &Value) -> String {
    match value {
        Value::Nil => "{ nil = true }".to_owned(),
        Value::Bool(b) => {
            if *b {
                "true".to_owned()
            } else {
                "false".to_owned()
            }
        }
        Value::Int(i) => i.to_string(),
        Value::Float(f) => format_float(*f),
        Value::String(s) => toml_quote(s),
        Value::Vec2(v) => format!(
            "{{ vec2 = [{}, {}] }}",
            format_float(f64::from(v.x)),
            format_float(f64::from(v.y))
        ),
        Value::Vec3(v) => format!(
            "{{ vec3 = [{}, {}, {}] }}",
            format_float(f64::from(v.x)),
            format_float(f64::from(v.y)),
            format_float(f64::from(v.z))
        ),
        Value::Vec4(v) => format!(
            "{{ vec4 = [{}, {}, {}, {}] }}",
            format_float(f64::from(v.x)),
            format_float(f64::from(v.y)),
            format_float(f64::from(v.z)),
            format_float(f64::from(v.w))
        ),
        Value::Quat(q) => format!(
            "{{ quat = [{}, {}, {}, {}] }}",
            format_float(f64::from(q.x)),
            format_float(f64::from(q.y)),
            format_float(f64::from(q.z)),
            format_float(f64::from(q.w))
        ),
        Value::Color(c) => format!(
            "{{ color = [{}, {}, {}, {}] }}",
            format_float(f64::from(c.r)),
            format_float(f64::from(c.g)),
            format_float(f64::from(c.b)),
            format_float(f64::from(c.a))
        ),
        Value::NodePath(p) => format!("{{ path = {} }}", toml_quote(p)),
        Value::ExtResource(id) => format!("{{ ext = {} }}", toml_quote(id)),
        Value::ResourceRef(p) => format!("{{ res = {} }}", toml_quote(p)),
        Value::Array(items) => {
            let mut out = String::from("[");
            for (i, item) in items.iter().enumerate() {
                if i > 0 {
                    out.push_str(", ");
                }
                out.push_str(&write_value(item));
            }
            out.push(']');
            out
        }
        Value::Table(map) => {
            let mut out = String::from("{ ");
            for (i, (k, v)) in map.iter().enumerate() {
                if i > 0 {
                    out.push_str(", ");
                }
                out.push_str(&toml_key(k));
                out.push_str(" = ");
                out.push_str(&write_value(v));
            }
            out.push_str(" }");
            out
        }
    }
}

fn sorted_properties(list: &PropertyList) -> Vec<&Property> {
    let mut items: Vec<&Property> = list.iter().collect();
    items.sort_by(|a, b| a.key.cmp(&b.key));
    items
}

fn write_section(out: &mut String, section: &Section, is_header: bool, editor_version: &str) {
    let tag_key = toml_key(&section.tag);
    if is_header {
        let _ = writeln!(out, "[{tag_key}]");
        let _ = writeln!(out, "format = {CURRENT_FORMAT}");
        let _ = writeln!(out, "editor_version = {}", toml_quote(editor_version));
    } else {
        let _ = writeln!(out, "[[{tag_key}]]");
    }

    for attr in sorted_properties(&section.attributes) {
        if is_header && (attr.key == "format" || attr.key == "editor_version") {
            continue;
        }
        let _ = writeln!(out, "{} = {}", toml_key(&attr.key), write_value(&attr.value));
    }

    if !section.properties.is_empty() {
        let _ = writeln!(out, "[{tag_key}.props]");
        for prop in sorted_properties(&section.properties) {
            let _ = writeln!(out, "{} = {}", toml_key(&prop.key), write_value(&prop.value));
        }
    }
}

/// Writes `document` in canonical TOML format 2 order with the specified `editor_version`.
///
/// Mirrors `Mercury::mtext::Write`:
/// - First section is emitted as `[tag]` with `format = 2` and `editor_version`.
/// - Remaining sections are stable-sorted alphabetically by `tag` (preserving within-tag order),
///   separated by a single blank line.
/// - Attributes and properties within each section are sorted alphabetically by key.
pub fn write_with_editor_version(document: &Document, editor_version: &str) -> String {
    let Some((header, rest)) = document.sections.split_first() else {
        return String::new();
    };
    let mut out = String::new();
    write_section(&mut out, header, true, editor_version);

    let mut remaining: Vec<&Section> = rest.iter().collect();
    remaining.sort_by(|a, b| a.tag.cmp(&b.tag));
    for section in remaining {
        out.push('\n');
        write_section(&mut out, section, false, editor_version);
    }
    out
}

/// Writes `document` in canonical TOML format 2 order using [`DEFAULT_EDITOR_VERSION`].
pub fn write(document: &Document) -> String {
    write_with_editor_version(document, DEFAULT_EDITOR_VERSION)
}
