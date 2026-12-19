// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

use glam::{Quat, Vec2, Vec3, Vec4};
use mercury_mtext::{
    Color, DEFAULT_EDITOR_VERSION, Document, KeyIssueKind, KeySpec, PropertyList, Value,
    accept_misplaced_keys, check_keys, load_file, parse, parse_value, save_file, write,
    write_value,
};

fn repo_root() -> PathBuf {
    // CARGO_MANIFEST_DIR = <repo>/editor_gpui/crates/mercury-mtext
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .nth(3)
        .expect("repo root")
        .to_path_buf()
}

fn collect_example_mtext_files(dir: &Path, out: &mut Vec<PathBuf>) {
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        let name = entry.file_name();
        if name.to_str().is_some_and(|s| s.starts_with('.')) {
            continue;
        }
        if path.is_dir() {
            collect_example_mtext_files(&path, out);
        } else if let Some(ext) = path.extension().and_then(|e| e.to_str())
            && matches!(
                ext,
                "mproj" | "mmap" | "mprefab" | "masset" | "manim" | "minput" | "mimport"
            )
        {
            out.push(path);
        }
    }
}

fn props_to_map(list: &PropertyList) -> BTreeMap<String, Value> {
    list.iter()
        .map(|p| (p.key.clone(), p.value.clone()))
        .collect()
}

#[test]
fn parses_sections_attributes_and_values() {
    let source = r#"[mmap]
format = 2
editor_version = "test"

[[node]]
name = "Ball"
parent = "."

[node.props]
speed = 60.0
count = 3
alive = true
label = "a \"quoted\" \\ string"
position = { vec3 = [1.0, -2.5, 300.0] }
size = { vec2 = [2.0, 2.0] }
bounds = { vec4 = [1.0, 2.0, 3.0, 4.0] }
orient = { quat = [0.0, 0.0, 0.0, 1.0] }
tint = { color = [1.0, 0.5, 0.0, 1.0] }
tint3 = { color = [0.25, 0.5, 0.75] }
target = { path = "Walls/Left" }
material = { ext = "1" }
texture = { res = "res://ball.png" }
tags = [1, "two", [3.0]]
nothing = { nil = true }
"#;
    let doc = parse(source).expect("parse should succeed");
    assert_eq!(doc.sections.len(), 2);
    assert_eq!(doc.sections[0].tag, "mmap");
    assert_eq!(doc.sections[0].attributes.get_int("format", 0), 2);
    assert_eq!(doc.sections[0].line, 1);

    let section = &doc.sections[1];
    assert_eq!(section.tag, "node");
    assert_eq!(section.line, 5);
    assert_eq!(section.attributes.get_str("name", ""), "Ball");
    assert_eq!(section.attributes.get_str("parent", ""), ".");

    let p = &section.properties;
    assert_eq!(p.get("speed"), Some(&Value::Float(60.0)));
    assert_eq!(p.get("count"), Some(&Value::Int(3)));
    assert_eq!(p.get("alive"), Some(&Value::Bool(true)));
    assert_eq!(p.get_str("label", ""), "a \"quoted\" \\ string");
    assert_eq!(p.get("position"), Some(&Value::Vec3(Vec3::new(1.0, -2.5, 300.0))));
    assert_eq!(p.get("size"), Some(&Value::Vec2(Vec2::new(2.0, 2.0))));
    assert_eq!(
        p.get("bounds"),
        Some(&Value::Vec4(Vec4::new(1.0, 2.0, 3.0, 4.0)))
    );
    assert_eq!(
        p.get("orient"),
        Some(&Value::Quat(Quat::from_xyzw(0.0, 0.0, 0.0, 1.0)))
    );
    assert_eq!(
        p.get("tint"),
        Some(&Value::Color(Color::new(1.0, 0.5, 0.0, 1.0)))
    );
    assert_eq!(
        p.get("tint3"),
        Some(&Value::Color(Color::new(0.25, 0.5, 0.75, 1.0)))
    );
    assert_eq!(
        p.get("target"),
        Some(&Value::NodePath("Walls/Left".to_owned()))
    );
    assert_eq!(p.get("material"), Some(&Value::ExtResource("1".to_owned())));
    assert_eq!(
        p.get("texture"),
        Some(&Value::ResourceRef("res://ball.png".to_owned()))
    );
    let tags = p.get("tags").and_then(Value::as_array).expect("tags array");
    assert_eq!(tags.len(), 3);
    assert_eq!(tags[1].as_str(), Some("two"));
    assert!(p.get("nothing").is_some_and(Value::is_nil));
}

#[test]
fn write_then_parse_gives_same_document() {
    let mut doc = Document::new();
    {
        let header = doc.add("mmap");
        header
            .attributes
            .set("editor_version", DEFAULT_EDITOR_VERSION);
        header.attributes.set("format", 2i64);
    }
    {
        let ext = doc.add("ext_resource");
        ext.attributes.set("id", "1");
        ext.attributes.set("path", "res://ball.png");
        ext.attributes.set("type", "Texture");
    }
    {
        let node = doc.add("node");
        node.attributes.set("name", "Ball");
        node.attributes.set("parent", ".");
        node.properties.set("alive", true);
        node.properties.set("big", 1.0e20_f64);
        node.properties.set("bounds", Vec4::new(1.0, 2.0, 3.0, 4.0));
        node.properties.set("count", 3i64);
        node.properties.set(
            "items",
            Value::Array(vec![
                Value::Int(1),
                Value::NodePath(".".to_owned()),
                Value::Array(vec![Value::Float(2.5)]),
            ]),
        );
        node.properties.set("label", "line\nbreak\t\"q\"");
        node.properties
            .set("material", Value::ExtResource("1".to_owned()));
        node.properties.set("nothing", Value::Nil);
        node.properties
            .set("orient", Quat::from_xyzw(0.0, 0.5, 0.0, 1.0));
        node.properties.set("position", Vec3::new(0.5, -2.0, 300.0));
        node.properties.set("size", Vec2::new(2.0, 0.25));
        node.properties.set("speed", 0.45_f64);
        node.properties
            .set("target", Value::NodePath("Walls/Left".to_owned()));
        node.properties
            .set("texture", Value::ResourceRef("res://ball.png".to_owned()));
        node.properties
            .set("tint", Color::new(1.0, 0.5, 0.0, 0.8));
        node.properties.set("whole", 60.0_f64);
    }

    let text = write(&doc);
    assert!(text.contains("[mmap]\n"), "{text}");
    assert!(text.contains("format = 2\n"), "{text}");
    assert!(
        text.contains(&format!("editor_version = \"{DEFAULT_EDITOR_VERSION}\"\n")),
        "{text}"
    );
    assert!(text.contains("[[node]]\n"), "{text}");
    assert!(text.contains("[node.props]\n"), "{text}");
    assert!(
        text.contains("position = { vec3 = [0.5, -2.0, 300.0] }"),
        "{text}"
    );
    assert!(
        text.contains("bounds = { vec4 = [1.0, 2.0, 3.0, 4.0] }"),
        "{text}"
    );
    assert!(
        text.contains("orient = { quat = [0.0, 0.5, 0.0, 1.0] }"),
        "{text}"
    );
    assert!(text.contains("material = { ext = \"1\" }"), "{text}");
    assert!(text.contains("nothing = { nil = true }"), "{text}");

    let reparsed = parse(&text).expect("reparse should succeed");
    assert_eq!(reparsed, doc);
    assert_eq!(write(&reparsed), text);
}

#[test]
fn writer_is_canonical() {
    let mut doc = Document::new();
    doc.add("mmap").attributes.set("format", 1i64);
    {
        let node = doc.add("node");
        node.attributes.set("parent", ".");
        node.attributes.set("name", "Ball");
    }
    {
        let comp = doc.add("component");
        comp.attributes.set("type", "Transform");
        comp.properties.set("speed", 0.45_f64);
        comp.properties.set("alive", true);
    }
    {
        let ext = doc.add("ext_resource");
        ext.attributes.set("path", "res://a.png");
        ext.attributes.set("id", "1");
    }
    {
        let walls = doc.add("node");
        walls.attributes.set("name", "Walls");
        walls.attributes.set("parent", ".");
    }

    let once = write(&doc);
    let comp_pos = once.find("[[component]]").expect("component");
    let ext_pos = once.find("[[ext_resource]]").expect("ext_resource");
    let node_pos = once.find("[[node]]").expect("node");
    assert!(comp_pos < ext_pos && ext_pos < node_pos, "{once}");
    assert!(once.contains("name = \"Ball\"\nparent = \".\"\n"), "{once}");

    let reparsed = parse(&once).expect("reparse");
    assert_eq!(write(&reparsed), once);
}

#[test]
fn float_fields_print_at_float_precision() {
    assert_eq!(write_value(&Value::Float(f64::from(0.45_f32))), "0.45");
    assert_eq!(write_value(&Value::Float(0.1)), "0.1");
    assert_eq!(write_value(&Value::Float(-0.0)), "0.0");
    assert_eq!(
        write_value(&Value::Vec3(Vec3::new(-0.0, 1.0, 2.0))),
        "{ vec3 = [0.0, 1.0, 2.0] }"
    );
    assert_eq!(write_value(&Value::Float(f64::INFINITY)), "inf");
    assert_eq!(write_value(&Value::Float(f64::NEG_INFINITY)), "-inf");
    assert_eq!(write_value(&Value::Float(f64::NAN)), "0.0");
}

#[test]
fn reports_errors_with_line_numbers() {
    let err = parse("[mmap]\nformat = 2\nbad =\n").unwrap_err();
    assert_eq!(err.line, 3);
    let err = parse("[mmap]\nformat = 2\ns = \"unterminated\n").unwrap_err();
    assert_eq!(err.line, 3);
}

#[test]
fn tagged_tables_are_strict() {
    let err = parse("[mmap]\nformat = 2\nx = { vec3 = [1.0, 2.0, 3.0], foo = 1 }\n").unwrap_err();
    assert_eq!(err.line, 3);
    assert_eq!(err.column, 5);

    let err = parse("[mmap]\nformat = 2\nx = { nil = false }\n").unwrap_err();
    assert_eq!(err.line, 3);
    assert!(err.message.contains("nil"), "{}", err.message);

    let err = parse("[mmap]\nformat = 2\nx = {}\n").unwrap_err();
    assert_eq!(err.line, 3);
    assert!(err.message.contains("empty"), "{}", err.message);

    let err = parse("[mmap]\nformat = 2\nx = { bogus = 1 }\n").unwrap_err();
    assert_eq!(err.line, 3);
    assert!(err.message.contains("unsupported value tag"), "{}", err.message);
}

#[test]
fn parse_value_matches_cpp() {
    assert_eq!(parse_value("0.45").unwrap(), Value::Float(0.45));
    assert_eq!(parse_value("-12").unwrap(), Value::Int(-12));
    assert_eq!(parse_value("true").unwrap(), Value::Bool(true));
    assert_eq!(parse_value("{ nil = true }").unwrap(), Value::Nil);
    assert_eq!(
        parse_value("\"a\\nb\"").unwrap(),
        Value::String("a\nb".to_owned())
    );
    assert_eq!(
        parse_value("{ vec2 = [1, 2] }").unwrap(),
        Value::Vec2(Vec2::new(1.0, 2.0))
    );
    assert_eq!(
        parse_value("{ vec3 = [1, 2, 3] }").unwrap(),
        Value::Vec3(Vec3::new(1.0, 2.0, 3.0))
    );
    assert_eq!(
        parse_value("{ vec4 = [1, 2, 3, 4] }").unwrap(),
        Value::Vec4(Vec4::new(1.0, 2.0, 3.0, 4.0))
    );
    assert_eq!(
        parse_value("{ quat = [0, 0, 0, 1] }").unwrap(),
        Value::Quat(Quat::IDENTITY)
    );
    assert_eq!(
        parse_value("{ res = \"res://a.png\" }").unwrap(),
        Value::ResourceRef("res://a.png".to_owned())
    );
    assert!(parse_value("{ vec3 = [1.0, 2.0] }").is_err());
    assert!(parse_value("").is_err());
    assert!(parse_value("1\nx = 2").is_err());
    assert!(parse_value("1\n[t]").is_err());
    assert!(parse_value("Vector3(1, 2, 3)").is_err());
    assert!(parse_value("null").is_err());
}

#[test]
fn reader_groups_sections_by_tag() {
    let source = r#"[mmap]
format = 2
editor_version = "test"

[[component]]
node = "."
type = "Transform"

[component.props]
position = { vec3 = [0.0, 0.0, 0.0] }

[[node]]
name = "Ball"

[node.props]
speed = 60.0

[[node]]
name = "Walls"
parent = "."
"#;
    let doc = parse(source).expect("parse");
    assert_eq!(doc.sections.len(), 4);
    assert_eq!(doc.sections[0].tag, "mmap");
    assert_eq!(doc.sections[1].tag, "component");
    assert_eq!(doc.sections[2].tag, "node");
    assert_eq!(doc.sections[3].tag, "node");
    assert_eq!(doc.sections[2].attributes.get_str("name", ""), "Ball");
    assert_eq!(doc.sections[3].attributes.get_str("name", ""), "Walls");
    assert_eq!(doc.sections[3].attributes.get_str("parent", ""), ".");
    assert_eq!(doc.sections[2].properties.get_float("speed", 0.0), 60.0);
    assert_eq!(
        doc.sections[1].properties.get("position"),
        Some(&Value::Vec3(Vec3::ZERO))
    );
}

#[test]
fn reader_rejects_old_and_newer_formats() {
    let err = parse("[mmap]\nformat = 1\n").unwrap_err();
    assert!(
        err.message.contains("format 1 is not supported"),
        "{}",
        err.message
    );

    let err = parse("[mmap]\nformat = 3\neditor_version = \"1.2.0\"\n").unwrap_err();
    assert!(
        err.message.contains("format 3 is newer than this editor"),
        "{}",
        err.message
    );
    assert!(
        err.message.contains("written by editor 1.2.0"),
        "{}",
        err.message
    );
    assert!(err.message.contains("reads format 2"), "{}", err.message);

    let err = parse("[mmap]\nformat = 3\n").unwrap_err();
    assert_eq!(
        err.message,
        "format 3 is newer than this editor, which reads format 2"
    );

    assert!(parse("[mmap]\nformat = 2\n").is_ok());
    assert!(parse("[mmap]\n").is_err());
    assert!(parse("x = 1\n").is_err());
    assert!(parse("[mmap]\nformat = 2\n[other]\n").is_err());
}

#[test]
fn check_keys_and_accept_misplaced_keys() {
    let spec = KeySpec {
        tag: "action",
        attributes: &["name", "type", "control"],
        properties: &["bindings", "composites"],
        open_properties: false,
    };
    let mut doc = parse(
        r#"[minput]
format = 2

[[action]]
name = "Jump"
bindings = ["<Keyboard>/space"]
bogus_attr = 1
[action.props]
type = "button"
bogus_prop = 2
"#,
    )
    .expect("parse");

    let action = doc.find_mut("action").expect("action section");
    let issues = check_keys(action, &spec);
    assert_eq!(issues.len(), 4);
    assert!(issues.iter().any(|i| i.kind == KeyIssueKind::MisplacedAttribute && i.key == "bindings"));
    assert!(issues.iter().any(|i| i.kind == KeyIssueKind::UnknownAttribute && i.key == "bogus_attr"));
    assert!(issues.iter().any(|i| i.kind == KeyIssueKind::MisplacedProperty && i.key == "type"));
    assert!(issues.iter().any(|i| i.kind == KeyIssueKind::UnknownProperty && i.key == "bogus_prop"));

    accept_misplaced_keys(action, &spec);
    assert_eq!(action.attributes.get_str("type", ""), "button");
    assert!(action.properties.has("bindings"));
}

#[test]
fn save_and_load_file_atomic() {
    let dir = tempfile::tempdir().expect("tempdir");
    let path = dir.path().join("nested").join("test.mmap");
    let mut doc = Document::new();
    doc.add("mmap").attributes.set("format", 2i64);
    let node = doc.add("node");
    node.attributes.set("name", "Root");

    save_file(&path, &doc).expect("save_file");
    let loaded = load_file(&path).expect("load_file");
    assert_eq!(loaded.sections.len(), 2);
    assert_eq!(loaded.sections[1].attributes.get_str("name", ""), "Root");
}

#[test]
fn golden_round_trip_all_example_files() {
    let examples_dir = repo_root().join("examples");
    let mut files = Vec::new();
    collect_example_mtext_files(&examples_dir, &mut files);
    files.sort();
    assert!(
        files.len() >= 20,
        "expected many real example mtext files, found {}",
        files.len()
    );

    for file in &files {
        let source = fs::read_to_string(file)
            .unwrap_or_else(|e| panic!("failed to read {}: {e}", file.display()));
        let doc = parse(&source)
            .unwrap_or_else(|e| panic!("failed to parse {}: {e}", file.display()));
        assert!(
            !doc.sections.is_empty(),
            "{} produced empty document",
            file.display()
        );

        let written = write(&doc);
        let reparsed = parse(&written)
            .unwrap_or_else(|e| panic!("failed to reparse written {}: {e}", file.display()));

        // Canonical fixed-point stability: write(parse(write(doc))) == write(doc).
        let written_again = write(&reparsed);
        assert_eq!(
            written_again,
            written,
            "canonical writer not stable for {}",
            file.display()
        );

        // Semantic equivalence: every section tag, attribute map, and property map matches
        // (modulo canonicalized header editor_version if the original omitted or varied it).
        assert_eq!(
            doc.sections.len(),
            reparsed.sections.len(),
            "section count mismatch for {}",
            file.display()
        );
        for (i, (orig, rt)) in doc.sections.iter().zip(reparsed.sections.iter()).enumerate() {
            assert_eq!(
                orig.tag,
                rt.tag,
                "section[{i}] tag mismatch for {}",
                file.display()
            );
            let mut orig_attrs = props_to_map(&orig.attributes);
            let mut rt_attrs = props_to_map(&rt.attributes);
            if i == 0 {
                orig_attrs.remove("editor_version");
                rt_attrs.remove("editor_version");
            }
            assert_eq!(
                orig_attrs,
                rt_attrs,
                "section[{i}] ({}) attributes mismatch for {}",
                orig.tag,
                file.display()
            );
            assert_eq!(
                props_to_map(&orig.properties),
                props_to_map(&rt.properties),
                "section[{i}] ({}) properties mismatch for {}",
                orig.tag,
                file.display()
            );
        }
    }
}

#[test]
fn golden_round_trip_mprefab_manim_mimport_mschema() {
    let fixtures = [
        (
            "enemy.mprefab",
            r#"[mprefab]
format = 2
editor_version = "1.0.0"

[[component]]
node = "."
type = "Transform"
[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }

[[node]]
name = "Enemy"
tag = "enemy"
"#,
        ),
        (
            "character.manim",
            r#"[manimator]
format = 2
editor_version = "1.0.0"

[[layer]]
name = "Base"
[layer.props]
weight = 1.0

[[model]]
[model.props]
loop_clips = ["Idle", "Run"]
model = { res = "res://models/hero.glb" }

[[parameter]]
default = 0.0
name = "speed"
type = "float"

[[state]]
default = true
layer = "Base"
name = "Idle"
[state.props]
clip = "Idle"

[[transition]]
from = "Idle"
layer = "Base"
to = "Idle"
[transition.props]
conditions = [["speed", "greater", 0.1]]
duration = 0.25
"#,
        ),
        (
            "hero.glb.mimport",
            r#"[mimport]
format = 2
editor_version = "1.0.0"
[mimport.props]
convention = "gltf"
scale = 1.0

[[material]]
name = "Body"
[material.props]
color = { color = [0.8, 0.2, 0.2, 1.0] }
metallic = 0.1
"#,
        ),
        (
            "scripts.mschema",
            r#"[mschema]
format = 2
editor_version = "1.0.0"

[[field]]
name = "speed"
script = "Player"
[field.props]
default = 6.5

[[script]]
name = "Player"
"#,
        ),
    ];

    for (name, source) in fixtures {
        let doc = parse(source).unwrap_or_else(|e| panic!("parse {name}: {e}"));
        let written = write(&doc);
        assert_eq!(written, source, "byte-for-byte canonical mismatch for {name}");
        let reparsed = parse(&written).unwrap_or_else(|e| panic!("reparse {name}: {e}"));
        assert_eq!(reparsed, doc, "semantic mismatch for {name}");
        assert_eq!(write(&reparsed), written, "fixed point mismatch for {name}");
    }
}

#[test]
fn byte_for_byte_identity_on_canonical_example_files() {
    let canonical_examples = [
        "examples/roll_a_ball/Content/Maps/main.mmap",
        "examples/roll_a_ball/Content/Assets/player.masset",
        "examples/roll_a_ball/Content/Input/actions.minput",
    ];
    for rel in canonical_examples {
        let path = repo_root().join(rel);
        let source = fs::read_to_string(&path).expect("read example");
        let doc = parse(&source).expect("parse example");
        let written = write(&doc);
        assert_eq!(written, source, "expected byte-for-byte identity for {rel}");
    }
}

#[test]
fn value_lenient_conversions_and_table_formatting() {
    assert_eq!(Value::Bool(true).to_bool(), Some(true));
    assert_eq!(Value::Int(1).to_bool(), Some(true));
    assert_eq!(Value::Int(0).to_bool(), Some(false));
    assert_eq!(Value::String("true".to_owned()).to_bool(), None);

    assert_eq!(Value::Int(7).to_int(), Some(7));
    assert_eq!(Value::Float(2.6).to_int(), Some(3));
    assert_eq!(Value::Bool(true).to_int(), Some(1));

    assert_eq!(Value::Float(1.5).to_float(), Some(1.5));
    assert_eq!(Value::Int(4).to_float(), Some(4.0));
    assert_eq!(Value::Bool(true).to_float(), None);

    let mut table = BTreeMap::new();
    table.insert("b".to_owned(), Value::Int(2));
    table.insert("a".to_owned(), Value::String("x".to_owned()));
    assert_eq!(write_value(&Value::Table(table)), "{ a = \"x\", b = 2 }");
}


