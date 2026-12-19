// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Helpers for building `mercury-fbs` FlatBuffers tables from `mercury-mtext` values.

use flatbuffers::{FlatBufferBuilder, WIPOffset};
use mercury_fbs::{
    ArrayValue, ArrayValueArgs, BoolValue, BoolValueArgs, Color, ColorValue, ColorValueArgs,
    CookedSection, CookedSectionArgs, ExtResourceValue, ExtResourceValueArgs, FloatValue,
    FloatValueArgs, IntValue, IntValueArgs, NodePathValue, NodePathValueArgs, PropertyEntry,
    PropertyEntryArgs, Quat, QuatValue, QuatValueArgs, ResourceRef, ResourceRefArgs, StringValue,
    StringValueArgs, VariantBox, VariantBoxArgs, VariantValue, Vec2, Vec2Value, Vec2ValueArgs,
    Vec3, Vec3Value, Vec3ValueArgs, Vec4, Vec4Value, Vec4ValueArgs, fnv1a_64,
};
use mercury_mtext::{PropertyList, Section, Value};

/// Builds a `ResourceRef` table for `path` (or `None` when `path` is empty).
pub fn make_resource_ref<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    path: &str,
) -> Option<WIPOffset<ResourceRef<'a>>> {
    if path.is_empty() {
        return None;
    }
    Some(make_resource_ref_always(fbb, path))
}

/// Always builds a `ResourceRef` table, even if `path` is empty (`path_hash = 0`).
pub fn make_resource_ref_always<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    path: &str,
) -> WIPOffset<ResourceRef<'a>> {
    let path_hash = if path.is_empty() {
        0
    } else {
        fnv1a_64(path.as_bytes())
    };
    let debug_path = if path.is_empty() {
        None
    } else {
        Some(fbb.create_string(path))
    };
    ResourceRef::create(
        fbb,
        &ResourceRefArgs {
            path_hash,
            debug_path,
        },
    )
}

/// Converts a `mercury_mtext::Value` into a `(VariantValue, Option<WIPOffset<UnionWIPOffset>>)`.
pub fn build_variant<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    value: &Value,
) -> (VariantValue, Option<WIPOffset<flatbuffers::UnionWIPOffset>>) {
    match value {
        Value::Nil => (VariantValue::NONE, None),
        Value::Bool(v) => {
            let tbl = BoolValue::create(fbb, &BoolValueArgs { v: *v });
            (VariantValue::BoolValue, Some(tbl.as_union_value()))
        }
        Value::Int(v) => {
            let tbl = IntValue::create(fbb, &IntValueArgs { v: *v });
            (VariantValue::IntValue, Some(tbl.as_union_value()))
        }
        Value::Float(v) => {
            let tbl = FloatValue::create(fbb, &FloatValueArgs { v: *v });
            (VariantValue::FloatValue, Some(tbl.as_union_value()))
        }
        Value::String(s) => {
            let s_off = fbb.create_string(s);
            let tbl = StringValue::create(fbb, &StringValueArgs { v: Some(s_off) });
            (VariantValue::StringValue, Some(tbl.as_union_value()))
        }
        Value::Vec2(v) => {
            let fbs_v = Vec2::new(v.x, v.y);
            let tbl = Vec2Value::create(fbb, &Vec2ValueArgs { v: Some(&fbs_v) });
            (VariantValue::Vec2Value, Some(tbl.as_union_value()))
        }
        Value::Vec3(v) => {
            let fbs_v = Vec3::new(v.x, v.y, v.z);
            let tbl = Vec3Value::create(fbb, &Vec3ValueArgs { v: Some(&fbs_v) });
            (VariantValue::Vec3Value, Some(tbl.as_union_value()))
        }
        Value::Vec4(v) => {
            let fbs_v = Vec4::new(v.x, v.y, v.z, v.w);
            let tbl = Vec4Value::create(fbb, &Vec4ValueArgs { v: Some(&fbs_v) });
            (VariantValue::Vec4Value, Some(tbl.as_union_value()))
        }
        Value::Quat(q) => {
            let fbs_q = Quat::new(q.x, q.y, q.z, q.w);
            let tbl = QuatValue::create(fbb, &QuatValueArgs { v: Some(&fbs_q) });
            (VariantValue::QuatValue, Some(tbl.as_union_value()))
        }
        Value::Color(c) => {
            let fbs_c = Color::new(c.r, c.g, c.b, c.a);
            let tbl = ColorValue::create(fbb, &ColorValueArgs { v: Some(&fbs_c) });
            (VariantValue::ColorValue, Some(tbl.as_union_value()))
        }
        Value::NodePath(p) => {
            let p_off = fbb.create_string(p);
            let tbl = NodePathValue::create(fbb, &NodePathValueArgs { path: Some(p_off) });
            (VariantValue::NodePathValue, Some(tbl.as_union_value()))
        }
        Value::ExtResource(id) => {
            let id_off = fbb.create_string(id);
            let tbl = ExtResourceValue::create(fbb, &ExtResourceValueArgs { id: Some(id_off) });
            (VariantValue::ExtResourceValue, Some(tbl.as_union_value()))
        }
        Value::ResourceRef(p) => {
            let tbl = make_resource_ref_always(fbb, p);
            (VariantValue::ResourceRef, Some(tbl.as_union_value()))
        }
        Value::Array(items) => {
            let mut boxed = Vec::with_capacity(items.len());
            for item in items {
                let (vt, vo) = build_variant(fbb, item);
                boxed.push(VariantBox::create(
                    fbb,
                    &VariantBoxArgs {
                        value_type: vt,
                        value: vo,
                    },
                ));
            }
            let vec = fbb.create_vector(&boxed);
            let tbl = ArrayValue::create(fbb, &ArrayValueArgs { items: Some(vec) });
            (VariantValue::ArrayValue, Some(tbl.as_union_value()))
        }
        Value::Table(_) => {
            // Fallback: encode arbitrary untyped inline table as canonical mtext string.
            let encoded = mercury_mtext::write_value(value);
            let s_off = fbb.create_string(&encoded);
            let tbl = StringValue::create(fbb, &StringValueArgs { v: Some(s_off) });
            (VariantValue::StringValue, Some(tbl.as_union_value()))
        }
    }
}

/// Converts a `mercury_mtext::PropertyList` into a vector of `PropertyEntry` offsets.
pub fn build_property_list<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    list: &PropertyList,
) -> Vec<WIPOffset<PropertyEntry<'a>>> {
    let mut entries = Vec::with_capacity(list.len());
    for prop in list.iter() {
        let key = fbb.create_string(&prop.key);
        let (value_type, value) = build_variant(fbb, &prop.value);
        entries.push(PropertyEntry::create(
            fbb,
            &PropertyEntryArgs {
                key: Some(key),
                value_type,
                value,
            },
        ));
    }
    entries
}

/// Converts a generic `mercury_mtext::Section` into a `CookedSection`.
pub fn build_cooked_section<'a>(
    fbb: &mut FlatBufferBuilder<'a>,
    section: &Section,
) -> WIPOffset<CookedSection<'a>> {
    let tag = fbb.create_string(&section.tag);
    let attrs = build_property_list(fbb, &section.attributes);
    let attrs_vec = if attrs.is_empty() {
        None
    } else {
        Some(fbb.create_vector(&attrs))
    };
    let props = build_property_list(fbb, &section.properties);
    let props_vec = if props.is_empty() {
        None
    } else {
        Some(fbb.create_vector(&props))
    };
    CookedSection::create(
        fbb,
        &CookedSectionArgs {
            tag: Some(tag),
            attributes: attrs_vec,
            properties: props_vec,
        },
    )
}
