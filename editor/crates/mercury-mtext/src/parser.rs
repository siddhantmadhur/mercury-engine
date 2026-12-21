// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::BTreeMap;
use std::fmt;

use glam::{Quat, Vec2, Vec3, Vec4};
use serde::de::{self, Deserialize, Deserializer, MapAccess, SeqAccess, Visitor};
use toml::Spanned;

use crate::{CURRENT_FORMAT, Color, Document, ParseError, PropertyList, Section, Value};

/// Maximum recursion depth for nested values (arrays), preventing stack overflow
/// on pathological inputs.
const MAX_VALUE_DEPTH: usize = 128;

#[derive(Debug)]
enum RawValue {
    Bool(bool),
    Int(i64),
    Float(f64),
    String(String),
    Array(Vec<Spanned<RawValue>>),
    Table(BTreeMap<Spanned<String>, Spanned<RawValue>>),
    Unsupported,
}

impl<'de> Deserialize<'de> for RawValue {
    fn deserialize<D>(deserializer: D) -> Result<Self, D::Error>
    where
        D: Deserializer<'de>,
    {
        struct RawValueVisitor;

        impl<'de> Visitor<'de> for RawValueVisitor {
            type Value = RawValue;

            fn expecting(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
                formatter.write_str("a TOML value")
            }

            fn visit_bool<E>(self, value: bool) -> Result<Self::Value, E> {
                Ok(RawValue::Bool(value))
            }

            fn visit_i64<E>(self, value: i64) -> Result<Self::Value, E> {
                Ok(RawValue::Int(value))
            }

            fn visit_u64<E>(self, value: u64) -> Result<Self::Value, E>
            where
                E: de::Error,
            {
                i64::try_from(value)
                    .map(RawValue::Int)
                    .map_err(|_| de::Error::custom("integer out of range"))
            }

            fn visit_f64<E>(self, value: f64) -> Result<Self::Value, E> {
                Ok(RawValue::Float(value))
            }

            fn visit_str<E>(self, value: &str) -> Result<Self::Value, E> {
                Ok(RawValue::String(value.to_owned()))
            }

            fn visit_string<E>(self, value: String) -> Result<Self::Value, E> {
                Ok(RawValue::String(value))
            }

            fn visit_seq<A>(self, mut seq: A) -> Result<Self::Value, A::Error>
            where
                A: SeqAccess<'de>,
            {
                let mut items = Vec::new();
                while let Some(elem) = seq.next_element::<Spanned<RawValue>>()? {
                    items.push(elem);
                }
                Ok(RawValue::Array(items))
            }

            fn visit_map<A>(self, mut map: A) -> Result<Self::Value, A::Error>
            where
                A: MapAccess<'de>,
            {
                let mut table = BTreeMap::new();
                while let Some((key, value)) =
                    map.next_entry::<Spanned<String>, Spanned<RawValue>>()?
                {
                    if key.get_ref() == "$__toml_private_datetime" {
                        return Ok(RawValue::Unsupported);
                    }
                    table.insert(key, value);
                }
                Ok(RawValue::Table(table))
            }
        }

        deserializer.deserialize_any(RawValueVisitor)
    }
}

/// Converts a byte offset in `source` to 1-based `(line, column)`.
fn line_col(source: &str, byte_offset: usize) -> (usize, usize) {
    let clamped = byte_offset.min(source.len());
    let prefix = &source[..clamped];
    let mut line = 1usize;
    let mut col = 1usize;
    for ch in prefix.chars() {
        if ch == '\n' {
            line += 1;
            col = 1;
        } else {
            col += 1;
        }
    }
    (line, col)
}

fn error_at_offset(source: &str, byte_offset: usize, message: impl Into<String>) -> ParseError {
    let (line, column) = line_col(source, byte_offset);
    ParseError {
        line,
        column,
        message: message.into(),
    }
}

fn toml_error(source: &str, err: &toml::de::Error) -> ParseError {
    let offset = err.span().map(|s| s.start).unwrap_or(0);
    error_at_offset(source, offset, err.message())
}

fn raw_to_f32(raw: &RawValue) -> Option<f32> {
    match raw {
        RawValue::Int(v) => Some(*v as f32),
        RawValue::Float(v) => Some(*v as f32),
        _ => None,
    }
}

fn parse_float_array(
    source: &str,
    node_offset: usize,
    raw: &RawValue,
    tag: &str,
    expected_len: usize,
    len_err: &str,
) -> Result<Vec<f32>, ParseError> {
    let RawValue::Array(items) = raw else {
        return Err(error_at_offset(source, node_offset, len_err));
    };
    if items.len() != expected_len {
        return Err(error_at_offset(source, node_offset, len_err));
    }
    let mut out = Vec::with_capacity(expected_len);
    for item in items {
        let Some(v) = raw_to_f32(item.get_ref()) else {
            return Err(error_at_offset(
                source,
                node_offset,
                format!("{tag} needs numbers"),
            ));
        };
        out.push(v);
    }
    Ok(out)
}

fn raw_to_value(
    source: &str,
    spanned: &Spanned<RawValue>,
    depth: usize,
) -> Result<Value, ParseError> {
    if depth > MAX_VALUE_DEPTH {
        return Err(error_at_offset(
            source,
            spanned.span().start,
            "value nesting depth exceeded",
        ));
    }
    let offset = spanned.span().start;
    match spanned.get_ref() {
        RawValue::Bool(v) => Ok(Value::Bool(*v)),
        RawValue::Int(v) => Ok(Value::Int(*v)),
        RawValue::Float(v) => Ok(Value::Float(*v)),
        RawValue::String(s) => Ok(Value::String(s.clone())),
        RawValue::Array(items) => {
            let mut out = Vec::with_capacity(items.len());
            for item in items {
                out.push(raw_to_value(source, item, depth + 1)?);
            }
            Ok(Value::Array(out))
        }
        RawValue::Table(table) => {
            if table.is_empty() {
                return Err(error_at_offset(
                    source,
                    offset,
                    "empty table value; values are tagged inline tables like { nil = true }",
                ));
            }
            if table.len() == 2
                && table
                    .keys()
                    .all(|k| matches!(k.get_ref().as_str(), "src" | "dst"))
                && table.keys().any(|k| k.get_ref() == "src")
                && table.keys().any(|k| k.get_ref() == "dst")
            {
                let mut map = BTreeMap::new();
                for (k, v) in table {
                    map.insert(k.get_ref().clone(), raw_to_value(source, v, depth + 1)?);
                }
                return Ok(Value::Table(map));
            }
            if table.len() != 1 {
                return Err(error_at_offset(
                    source,
                    offset,
                    "inline table values carry exactly one tag, like { vec2 = [x, y] }",
                ));
            }
            let (key, val) = table.iter().next().expect("table len is 1");
            let tag = key.get_ref().as_str();
            match tag {
                "nil" => match val.get_ref() {
                    RawValue::Bool(true) => Ok(Value::Nil),
                    _ => Err(error_at_offset(source, offset, "{ nil = true } expected")),
                },
                "vec2" => {
                    let c = parse_float_array(
                        source,
                        offset,
                        val.get_ref(),
                        "vec2",
                        2,
                        "vec2 needs two numbers",
                    )?;
                    Ok(Value::Vec2(Vec2::new(c[0], c[1])))
                }
                "vec3" => {
                    let c = parse_float_array(
                        source,
                        offset,
                        val.get_ref(),
                        "vec3",
                        3,
                        "vec3 needs three numbers",
                    )?;
                    Ok(Value::Vec3(Vec3::new(c[0], c[1], c[2])))
                }
                "vec4" => {
                    let c = parse_float_array(
                        source,
                        offset,
                        val.get_ref(),
                        "vec4",
                        4,
                        "vec4 needs four numbers",
                    )?;
                    Ok(Value::Vec4(Vec4::new(c[0], c[1], c[2], c[3])))
                }
                "quat" => {
                    let c = parse_float_array(
                        source,
                        offset,
                        val.get_ref(),
                        "quat",
                        4,
                        "quat needs four numbers",
                    )?;
                    Ok(Value::Quat(Quat::from_xyzw(c[0], c[1], c[2], c[3])))
                }
                "color" => {
                    let RawValue::Array(items) = val.get_ref() else {
                        return Err(error_at_offset(
                            source,
                            offset,
                            "color needs three or four numbers",
                        ));
                    };
                    if items.len() != 3 && items.len() != 4 {
                        return Err(error_at_offset(
                            source,
                            offset,
                            "color needs three or four numbers",
                        ));
                    }
                    let mut c = [0.0f32, 0.0f32, 0.0f32, 1.0f32];
                    for (i, item) in items.iter().enumerate() {
                        let Some(v) = raw_to_f32(item.get_ref()) else {
                            return Err(error_at_offset(source, offset, "color needs numbers"));
                        };
                        c[i] = v;
                    }
                    Ok(Value::Color(Color::new(c[0], c[1], c[2], c[3])))
                }
                "path" | "ext" | "res" => {
                    let RawValue::String(text) = val.get_ref() else {
                        return Err(error_at_offset(
                            source,
                            offset,
                            format!("{{ {tag} = \"...\" }} expected"),
                        ));
                    };
                    match tag {
                        "path" => Ok(Value::NodePath(text.clone())),
                        "ext" => Ok(Value::ExtResource(text.clone())),
                        "res" => Ok(Value::ResourceRef(text.clone())),
                        _ => unreachable!(),
                    }
                }
                other => Err(error_at_offset(
                    source,
                    offset,
                    format!("unsupported value tag '{other}'"),
                )),
            }
        }
        RawValue::Unsupported => Err(error_at_offset(source, offset, "unsupported value type")),
    }
}

fn raw_table_to_property_list(
    source: &str,
    table: &BTreeMap<Spanned<String>, Spanned<RawValue>>,
) -> Result<PropertyList, ParseError> {
    let mut out = PropertyList::new();
    for (key, value) in table {
        let item = raw_to_value(source, value, 0)?;
        out.set(key.get_ref().clone(), item);
    }
    Ok(out)
}

fn raw_table_to_section(
    source: &str,
    tag: String,
    table: &BTreeMap<Spanned<String>, Spanned<RawValue>>,
    span_start: usize,
) -> Result<Section, ParseError> {
    let (line, _) = line_col(source, span_start);
    let mut section = Section {
        tag,
        attributes: PropertyList::new(),
        properties: PropertyList::new(),
        line,
    };
    for (key, value) in table {
        // The [tag.props] sub-table carries the section's properties; a scalar
        // "props" key stays an attribute like any other.
        if key.get_ref() == "props"
            && let RawValue::Table(props_table) = value.get_ref()
        {
            section.properties = raw_table_to_property_list(source, props_table)?;
            continue;
        }
        let item = raw_to_value(source, value, 0)?;
        section.attributes.set(key.get_ref().clone(), item);
    }
    Ok(section)
}

/// Parses an `mtext` (TOML format 2) document.
///
/// Mirrors `Mercury::mtext::Parse`:
/// - Exactly one plain `[tag]` table serves as the file header (kept at `sections[0]`).
/// - Every other top-level entry must be a `[[tag]]` array of tables, grouped in sorted
///   alphabetical order by tag (preserving within-tag order).
/// - Validates `format = 2`, rejecting older formats and newer formats with clear messages.
pub fn parse(source: &str) -> Result<Document, ParseError> {
    let root: BTreeMap<Spanned<String>, Spanned<RawValue>> =
        toml::from_str(source).map_err(|e| toml_error(source, &e))?;

    let mut document = Document::new();
    let mut header: Option<Section> = None;

    for (key, value) in &root {
        let tag = key.get_ref().clone();
        match value.get_ref() {
            RawValue::Table(table) => {
                if header.is_some() {
                    return Err(error_at_offset(
                        source,
                        value.span().start,
                        format!("expected [[{tag}]] but found a second header table"),
                    ));
                }
                let section = raw_table_to_section(source, tag, table, key.span().start)?;
                header = Some(section);
            }
            RawValue::Array(array) => {
                if array.is_empty()
                    || !array
                        .iter()
                        .all(|elem| matches!(elem.get_ref(), RawValue::Table(_)))
                {
                    return Err(error_at_offset(
                        source,
                        value.span().start,
                        format!("expected a [[{tag}]] section"),
                    ));
                }
                for elem in array {
                    let RawValue::Table(table) = elem.get_ref() else {
                        unreachable!();
                    };
                    let section =
                        raw_table_to_section(source, tag.clone(), table, elem.span().start)?;
                    document.sections.push(section);
                }
            }
            _ => {
                return Err(error_at_offset(
                    source,
                    value.span().start,
                    format!("expected a [[{tag}]] section"),
                ));
            }
        }
    }

    let Some(header) = header else {
        return Err(error_at_offset(
            source,
            0,
            "the file needs a [header] table with format = 2",
        ));
    };

    let format = header.attributes.get("format");
    let Some(Value::Int(fmt_version)) = format else {
        return Err(error_at_offset(
            source,
            0,
            format!("the [{}] header needs format = {CURRENT_FORMAT}", header.tag),
        ));
    };

    if *fmt_version < CURRENT_FORMAT {
        return Err(error_at_offset(
            source,
            0,
            format!(
                "format {fmt_version} is not supported; this editor reads format {CURRENT_FORMAT}"
            ),
        ));
    }

    if *fmt_version > CURRENT_FORMAT {
        let version = header.attributes.get_string("editor_version", "");
        let suffix = if version.is_empty() {
            String::new()
        } else {
            format!(" (written by editor {version})")
        };
        return Err(error_at_offset(
            source,
            0,
            format!(
                "format {fmt_version} is newer than this editor, which reads format {CURRENT_FORMAT}{suffix}"
            ),
        ));
    }

    document.sections.insert(0, header);
    Ok(document)
}

/// Parses a single `mtext` (TOML format 2) value literal, e.g. `"{ vec3 = [1.0, 2.0, 3.0] }"` or `"60"`.
///
/// Mirrors `Mercury::mtext::ParseValue`: trailing keys or tables after the value are rejected.
pub fn parse_value(source: &str) -> Result<Value, ParseError> {
    let wrapped = format!("v = {source}");
    let root: BTreeMap<Spanned<String>, Spanned<RawValue>> =
        toml::from_str(&wrapped).map_err(|e| toml_error(&wrapped, &e))?;
    if root.len() != 1 {
        return Err(ParseError {
            line: 1,
            column: 1,
            message: "expected a single value".to_owned(),
        });
    }
    let (key, value) = root.iter().next().expect("root len is 1");
    if key.get_ref() != "v" {
        return Err(ParseError {
            line: 1,
            column: 1,
            message: "expected a single value".to_owned(),
        });
    }
    raw_to_value(&wrapped, value, 0)
}
