// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 Rust port of the C++ scene RPC test suites covering all 12 scene tools:
//! - `tests/rpc_tools_scene_json_test.cc`
//! - `tests/rpc_tools_scene_read_test.cc`
//! - `tests/rpc_tools_scene_write_test.cc`
//! - `tests/rpc_tools_authoring_assets_test.cc` (`create_or_update_asset`)
//! - `tests/rpc_tools_m5_test.cc` (`wire_event_callback`, `create_prefab_from_node`)

use std::collections::{BTreeSet, HashMap};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

use glam::{Mat4, Quat, Vec2, Vec3};
use mercury_mtext::{Color, Value};
use mercury_scene::map::{ComponentData, EditorScene, Map, euler_degrees_to_quat};
use mercury_scene::scene_ops::{
    EditorStateMeta, NodeWorldBounds, RaycastHit, SCENE_TOOL_NAMES, SceneToolContext,
    SceneToolError, SpatialNodeBounds, SpatialQueryProvider, dispatch_scene_tool, is_scene_tool,
    json_to_property_value, node_to_json, resolve_node_ref,
};
use mercury_scene::scene_view::ViewState;
use mercury_scene::undo::HUMAN_SOURCE;
use mercury_schema::{
    ComponentSchema, FieldSchema, FieldType, MethodSchema, SchemaRegistry, mtext_value_to_json,
};
use serde_json::{Value as JsonValue, json};
use tempfile::TempDir;

// ------------------------------------------------------------ Test Fixture ---

fn repo_root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(Path::parent)
        .and_then(Path::parent)
        .expect("repo root")
        .to_path_buf()
}

fn copy_dir_recursive(src: &Path, dst: &Path) {
    fs::create_dir_all(dst).expect("create dir");
    for entry in fs::read_dir(src).expect("read dir").flatten() {
        let path = entry.path();
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        if name_str.starts_with('.') {
            continue;
        }
        let target = dst.join(&name);
        if path.is_dir() {
            copy_dir_recursive(&path, &target);
        } else if path.is_file() {
            fs::copy(&path, &target).expect("copy file");
        }
    }
}

/// Builds a rich engine + script schema matching all built-in components and
/// asset types exercised by the Roll-a-Ball scene RPC tests.
fn test_schema_registry() -> SchemaRegistry {
    let engine_json = r#"{
        "components": [
            {
                "name": "Transform",
                "category": "Core",
                "description": "Position, rotation and scale",
                "is_script": false,
                "removable": false,
                "fields": [
                    { "name": "position", "type": "Vector3", "default": [0.0, 0.0, 0.0] },
                    { "name": "rotation", "type": "Vector3", "default": [0.0, 0.0, 0.0] },
                    { "name": "scale", "type": "Vector3", "default": [1.0, 1.0, 1.0] }
                ]
            },
            {
                "name": "MeshRenderer",
                "category": "Rendering",
                "description": "Draws a mesh",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "mesh", "type": "enum", "default": "cube", "enum_values": ["cube", "sphere", "capsule", "cylinder", "plane", "quad"] },
                    { "name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "Material" },
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0] },
                    { "name": "visible", "type": "bool", "default": true },
                    { "name": "cast_shadows", "type": "bool", "default": true }
                ]
            },
            {
                "name": "SpriteRenderer",
                "category": "Rendering",
                "description": "Draws a 2D sprite",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "Material" },
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0] },
                    { "name": "flip_x", "type": "bool", "default": false }
                ]
            },
            {
                "name": "Rigidbody",
                "category": "Physics",
                "description": "Physics body",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "motion_type", "type": "enum", "default": "dynamic", "enum_values": ["static", "kinematic", "dynamic"] },
                    { "name": "mass", "type": "float", "default": 1.0 },
                    { "name": "use_gravity", "type": "bool", "default": true },
                    { "name": "gravity_factor", "type": "float", "default": 1.0 },
                    { "name": "linear_damping", "type": "float", "default": 0.05 },
                    { "name": "angular_damping", "type": "float", "default": 0.05 }
                ]
            },
            {
                "name": "BoxCollider",
                "category": "Physics",
                "description": "Box collision shape",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "size", "type": "Vector3", "default": [1.0, 1.0, 1.0] },
                    { "name": "is_trigger", "type": "bool", "default": false },
                    { "name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial" }
                ]
            },
            {
                "name": "SphereCollider",
                "category": "Physics",
                "description": "Sphere collision shape",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "radius", "type": "float", "default": 0.5 },
                    { "name": "is_trigger", "type": "bool", "default": false },
                    { "name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial" }
                ]
            },
            {
                "name": "CapsuleCollider",
                "category": "Physics",
                "description": "Capsule collision shape",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "radius", "type": "float", "default": 0.5 },
                    { "name": "height", "type": "float", "default": 2.0 },
                    { "name": "is_trigger", "type": "bool", "default": false }
                ]
            },
            {
                "name": "CylinderCollider",
                "category": "Physics",
                "description": "Cylinder collision shape",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "radius", "type": "float", "default": 0.5 },
                    { "name": "height", "type": "float", "default": 2.0 }
                ]
            },
            {
                "name": "Camera",
                "category": "Rendering",
                "description": "Scene camera",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "fov", "type": "float", "default": 60.0 },
                    { "name": "current", "type": "bool", "default": true }
                ]
            },
            {
                "name": "DirectionalLight",
                "category": "Lighting",
                "description": "Sun light",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0] },
                    { "name": "intensity", "type": "float", "default": 1.0 }
                ]
            },
            {
                "name": "Animator",
                "category": "Animation",
                "description": "State machine animator",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "controller", "type": "Resource", "default": {"res": ""}, "asset_type": "AnimatorController" }
                ]
            }
        ],
        "asset_types": [
            {
                "name": "Material",
                "description": "PBR surface material",
                "fields": [
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0], "tooltip": "Base color" },
                    { "name": "roughness", "type": "float", "default": 0.5, "tooltip": "Surface roughness" },
                    { "name": "metallic", "type": "float", "default": 0.0, "tooltip": "Metallic factor" },
                    { "name": "unlit", "type": "bool", "default": false, "tooltip": "Disable lighting" },
                    { "name": "texture", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture" }
                ]
            },
            {
                "name": "PhysicsMaterial",
                "description": "Physics surface properties",
                "fields": [
                    { "name": "friction", "type": "float", "default": 0.5 },
                    { "name": "restitution", "type": "float", "default": 0.0 }
                ]
            }
        ]
    }"#;
    SchemaRegistry::from_json_str(engine_json).expect("valid test schema")
}

struct RollABallFixture {
    _temp: TempDir,
    root: PathBuf,
    scene: EditorScene,
    schema: SchemaRegistry,
    state: EditorStateMeta,
    client_id: String,
}

impl RollABallFixture {
    fn new() -> Self {
        let temp = TempDir::new().expect("tempdir");
        let src = repo_root().join("examples").join("roll_a_ball");
        copy_dir_recursive(&src, temp.path());
        let root = temp.path().to_path_buf();

        let mut scene = EditorScene::new();
        scene
            .open_map(&root, "res://Content/Maps/main.mmap")
            .expect("open roll_a_ball main.mmap");

        let state = EditorStateMeta {
            sdk_cmake_dir: "/sdk/cmake".to_owned(),
            player_path: "/sdk/bin/mercury_player".to_owned(),
            ..EditorStateMeta::default()
        };

        Self {
            _temp: temp,
            root,
            scene,
            schema: test_schema_registry(),
            state,
            client_id: "test-agent".to_owned(),
        }
    }

    fn root(&self) -> &Path {
        &self.root
    }

    fn map_text(&self) -> String {
        self.scene.map().save_to_string()
    }

    fn call(&mut self, tool: &str, args: JsonValue) -> Result<JsonValue, SceneToolError> {
        let mut ctx = SceneToolContext::new(
            &mut self.scene,
            &self.schema,
            &self.root,
            &self.client_id,
        )
        .with_state(self.state.clone());
        dispatch_scene_tool(tool, &args, &mut ctx)
    }

    fn call_with_spatial(
        &mut self,
        tool: &str,
        args: JsonValue,
        spatial: &dyn SpatialQueryProvider,
    ) -> Result<JsonValue, SceneToolError> {
        let mut ctx = SceneToolContext::new(
            &mut self.scene,
            &self.schema,
            &self.root,
            &self.client_id,
        )
        .with_state(self.state.clone())
        .with_spatial(spatial);
        dispatch_scene_tool(tool, &args, &mut ctx)
    }

    fn apply(
        &mut self,
        operations: JsonValue,
        select: Option<JsonValue>,
        dry_run: bool,
    ) -> Result<JsonValue, SceneToolError> {
        let mut args = json!({ "operations": operations });
        if let Some(sel) = select {
            args["select"] = sel;
        }
        if dry_run {
            args["dry_run"] = JsonValue::Bool(true);
        }
        self.call("apply_scene_operations", args)
    }

    fn uid_of(&self, path: &str) -> u64 {
        self.scene
            .map()
            .find_node(path)
            .unwrap_or_else(|| panic!("node not found: {path}"))
            .uid
    }

    fn node_at(&self, path: &str) -> Option<JsonValue> {
        let uid = resolve_node_ref(&self.scene, &json!({ "path": path })).ok()?;
        let node = self.scene.map().find_by_uid(uid)?;
        Some(node_to_json(&self.scene, node, true))
    }

    fn write_prefab(&self, name: &str, text: &str) {
        let dir = self.root.join("prefabs");
        fs::create_dir_all(&dir).expect("mkdir prefabs");
        fs::write(dir.join(name), text).expect("write prefab");
    }
}

fn names_of(nodes: &JsonValue) -> Vec<String> {
    nodes
        .as_array()
        .expect("array")
        .iter()
        .map(|n| n["name"].as_str().expect("name").to_owned())
        .collect()
}

fn props_of(node: &JsonValue, comp_type: &str) -> Option<JsonValue> {
    node.get("components")?
        .as_array()?
        .iter()
        .find(|c| c["type"].as_str() == Some(comp_type))
        .map(|c| c["props"].clone())
}

fn has_component(node: &JsonValue, comp_type: &str) -> bool {
    props_of(node, comp_type).is_some()
}

fn assert_near_arr(arr: &JsonValue, expected: &[f32], eps: f32) {
    let items = arr.as_array().expect("expected array");
    assert_eq!(items.len(), expected.len(), "length mismatch: {arr}");
    for (i, &exp) in expected.iter().enumerate() {
        let actual = items[i].as_f64().expect("number") as f32;
        assert!(
            (actual - exp).abs() <= eps,
            "index {i}: actual {actual} vs expected {exp} (arr={arr})"
        );
    }
}

struct WorldTransform {
    position: Vec3,
    rotation: Quat,
    scale: Vec3,
}

fn world_of(fx: &RollABallFixture, full_path: &str) -> WorldTransform {
    let mut world = WorldTransform {
        position: Vec3::ZERO,
        rotation: Quat::IDENTITY,
        scale: Vec3::ONE,
    };
    let parts: Vec<&str> = full_path.split('/').collect();
    for i in 1..=parts.len() {
        let prefix = parts[..i].join("/");
        let node = fx
            .node_at(&prefix)
            .unwrap_or_else(|| panic!("missing node {prefix}"));
        let t = &node["transform"];
        let pos = Vec3::new(
            t["position"][0].as_f64().unwrap() as f32,
            t["position"][1].as_f64().unwrap() as f32,
            t["position"][2].as_f64().unwrap() as f32,
        );
        let rot = Quat::from_xyzw(
            t["rotation"][0].as_f64().unwrap() as f32,
            t["rotation"][1].as_f64().unwrap() as f32,
            t["rotation"][2].as_f64().unwrap() as f32,
            t["rotation"][3].as_f64().unwrap() as f32,
        );
        let scale = Vec3::new(
            t["scale"][0].as_f64().unwrap() as f32,
            t["scale"][1].as_f64().unwrap() as f32,
            t["scale"][2].as_f64().unwrap() as f32,
        );
        world.position += world.rotation * (world.scale * pos);
        world.rotation = (world.rotation * rot).normalize();
        world.scale *= scale;
    }
    world
}

fn make_field(name: &str, field_type: FieldType, default_val: &Value) -> FieldSchema {
    FieldSchema {
        name: name.to_owned(),
        field_type,
        default: mtext_value_to_json(default_val),
        enum_values: Vec::new(),
        asset_type: String::new(),
        tooltip: String::new(),
        element: String::new(),
        runtime_writable: false,
        script_field_writable: false,
    }
}

struct EveryFieldCase {
    field: FieldSchema,
    sample_value: Value,
    json_value: JsonValue,
}

fn every_field_cases() -> Vec<EveryFieldCase> {
    let mut mode = make_field("mode", FieldType::Enum, &Value::String("slow".to_owned()));
    mode.enum_values = vec!["slow".into(), "fast".into(), "ludicrous".into()];

    let mut asset = make_field("material", FieldType::Resource, &Value::ResourceRef(String::new()));
    asset.asset_type = "Material".to_owned();

    let mut ints = make_field("ids", FieldType::List, &Value::Array(vec![]));
    ints.element = "int".to_owned();

    let mut names = make_field("names", FieldType::List, &Value::Array(vec![]));
    names.element = "string".to_owned();

    let mut assets = make_field("materials", FieldType::List, &Value::Array(vec![]));
    assets.element = "Resource".to_owned();

    vec![
        EveryFieldCase {
            field: make_field("flag", FieldType::Bool, &Value::Bool(false)),
            sample_value: Value::Bool(true),
            json_value: json!(true),
        },
        EveryFieldCase {
            field: make_field("count", FieldType::Int, &Value::Int(0)),
            sample_value: Value::Int(-7),
            json_value: json!(-7),
        },
        EveryFieldCase {
            field: make_field("speed", FieldType::Float, &Value::Float(1.0)),
            sample_value: Value::Float(2.5),
            json_value: json!(2.5),
        },
        EveryFieldCase {
            field: make_field("label", FieldType::String, &Value::String(String::new())),
            sample_value: Value::String("hi".to_owned()),
            json_value: json!("hi"),
        },
        EveryFieldCase {
            field: make_field("size", FieldType::Vector2, &Value::Vec2(Vec2::ZERO)),
            sample_value: Value::Vec2(Vec2::new(1.5, -2.0)),
            json_value: json!([1.5, -2.0]),
        },
        EveryFieldCase {
            field: make_field("offset", FieldType::Vector3, &Value::Vec3(Vec3::ZERO)),
            sample_value: Value::Vec3(Vec3::new(0.25, 8.0, -1.0)),
            json_value: json!([0.25, 8.0, -1.0]),
        },
        EveryFieldCase {
            field: make_field("tint", FieldType::Color, &Value::Color(Color::WHITE)),
            sample_value: Value::Color(Color::new(1.0, 0.5, 0.25, 0.75)),
            json_value: json!([1.0, 0.5, 0.25, 0.75]),
        },
        EveryFieldCase {
            field: make_field("target", FieldType::NodePath, &Value::NodePath(String::new())),
            sample_value: Value::NodePath("Walls/North".to_owned()),
            json_value: json!({ "path": "Walls/North" }),
        },
        EveryFieldCase {
            field: asset,
            sample_value: Value::ResourceRef("res://Content/Assets/wall.masset".to_owned()),
            json_value: json!({ "res": "res://Content/Assets/wall.masset" }),
        },
        EveryFieldCase {
            field: mode,
            sample_value: Value::String("fast".to_owned()),
            json_value: json!("fast"),
        },
        EveryFieldCase {
            field: ints,
            sample_value: Value::Array(vec![Value::Int(1), Value::Int(2)]),
            json_value: json!([1, 2]),
        },
        EveryFieldCase {
            field: names,
            sample_value: Value::Array(vec![
                Value::String("a".to_owned()),
                Value::String("b".to_owned()),
            ]),
            json_value: json!(["a", "b"]),
        },
        EveryFieldCase {
            field: assets,
            sample_value: Value::Array(vec![Value::ResourceRef(
                "res://Content/Assets/wall.masset".to_owned(),
            )]),
            json_value: json!([{ "res": "res://Content/Assets/wall.masset" }]),
        },
        EveryFieldCase {
            field: make_field("on_hit", FieldType::Event, &Value::Array(vec![])),
            sample_value: Value::Array(vec![Value::Array(vec![
                Value::NodePath("Walls".to_owned()),
                Value::String("Door".to_owned()),
                Value::String("Open".to_owned()),
                Value::Bool(true),
            ])]),
            json_value: json!([[{ "path": "Walls" }, "Door", "Open", true]]),
        },
    ]
}

const CRATE_PREFAB: &str = r#"[mprefab]
format = 2

[[node]]
name = "Crate"

[[node]]
name = "Lid"
parent = "."

[[component]]
node = "."
type = "Transform"
[component.props]
position = { vec3 = [1.0, 0.0, 0.0] }

[[component]]
node = "Lid"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }

[[component]]
node = "Lid"
type = "MeshRenderer"
"#;

// ================================================== scene_json parity tests ===

fn make_small_scene() -> (EditorScene, u64, u64, u64) {
    let mut scene = EditorScene::new();
    let root_uid = scene.map().root().uid;
    let child = scene.map_mut().add_node(Some(root_uid), "Child", None).unwrap();
    let grandchild = scene.map_mut().add_node(Some(child), "Grandchild", None).unwrap();
    let other = scene.map_mut().add_node(Some(root_uid), "Other", None).unwrap();
    (scene, child, grandchild, other)
}

#[test]
fn node_to_json_round_trips_every_field_type() {
    let (mut scene, _child, grandchild, _other) = make_small_scene();
    let cases = every_field_cases();
    let mut comp = ComponentData::new("Everything");
    for c in &cases {
        comp.properties.set(&c.field.name, c.sample_value.clone());
    }
    scene
        .map_mut()
        .find_by_uid_mut(grandchild)
        .unwrap()
        .components
        .push(comp);

    let serialized = node_to_json(&scene, scene.map().find_by_uid(grandchild).unwrap(), true);
    let wire: JsonValue = serde_json::from_str(&serialized.to_string()).unwrap();
    let props = props_of(&wire, "Everything").expect("Everything props");

    for c in &cases {
        let raw = props
            .get(&c.field.name)
            .unwrap_or_else(|| panic!("missing {}", c.field.name));
        let back = json_to_property_value(&c.field, raw, None)
            .unwrap_or_else(|e| panic!("{}: {e}", c.field.name));
        assert_eq!(back, c.sample_value, "field {}", c.field.name);
    }
}

#[test]
fn node_to_json_describes_the_node() {
    let (mut scene, child, _grandchild, _other) = make_small_scene();
    let mut tf = ComponentData::new("Transform");
    tf.properties.set("position", Vec3::new(1.0, 2.0, 3.0));
    tf.properties.set("rotation", Vec3::new(0.0, 90.0, 0.0));
    tf.properties.set("scale", Vec3::new(2.0, 2.0, 2.0));
    scene
        .map_mut()
        .find_by_uid_mut(child)
        .unwrap()
        .components
        .push(tf);

    let plain = node_to_json(&scene, scene.map().find_by_uid(child).unwrap(), false);
    assert_eq!(plain["name"], "Child");
    assert_eq!(plain["uid"], child);
    assert_eq!(plain["path"], "Root/Child");
    assert_eq!(plain["node_path"], "Child");
    assert_eq!(plain["parent_uid"], scene.map().root().uid);
    assert_eq!(plain["child_count"], 1);
    assert!(plain.get("components").is_none());
    assert_near_arr(&plain["transform"]["position"], &[1.0, 2.0, 3.0], 1e-5);
    assert_near_arr(&plain["transform"]["euler_degrees"], &[0.0, 90.0, 0.0], 1e-5);
    assert_near_arr(&plain["transform"]["scale"], &[2.0, 2.0, 2.0], 1e-5);
    assert_near_arr(
        &plain["transform"]["rotation"],
        &[
            0.0,
            std::f32::consts::FRAC_1_SQRT_2,
            0.0,
            std::f32::consts::FRAC_1_SQRT_2,
        ],
        1e-5,
    );

    let full = node_to_json(&scene, scene.map().find_by_uid(child).unwrap(), true);
    assert_eq!(full["components"].as_array().unwrap().len(), 1);
    assert_eq!(full["components"][0]["type"], "Transform");
    assert_near_arr(
        &full["components"][0]["props"]["position"],
        &[1.0, 2.0, 3.0],
        1e-5,
    );

    let root = node_to_json(&scene, scene.map().root(), false);
    assert!(root["parent_uid"].is_null());
    assert_eq!(root["node_path"], ".");
    assert_near_arr(&root["transform"]["scale"], &[1.0, 1.0, 1.0], 1e-5);
}

#[test]
fn resolve_node_by_uid_and_path_with_suggestions() {
    let (scene, child, grandchild, other) = make_small_scene();
    assert_eq!(resolve_node_ref(&scene, &json!({ "uid": child })).unwrap(), child);
    assert_eq!(
        resolve_node_ref(&scene, &json!({ "uid": grandchild.to_string() })).unwrap(),
        grandchild
    );
    assert_eq!(resolve_node_ref(&scene, &json!({ "uid": other })).unwrap(), other);

    assert_eq!(
        resolve_node_ref(&scene, &json!({ "path": "Root/Child/Grandchild" })).unwrap(),
        grandchild
    );
    assert_eq!(
        resolve_node_ref(&scene, &json!({ "path": "Root" })).unwrap(),
        scene.map().root().uid
    );
    assert_eq!(
        resolve_node_ref(&scene, &json!({ "path": "Child/Grandchild" })).unwrap(),
        grandchild
    );
    assert_eq!(
        resolve_node_ref(&scene, &json!({ "path": "." })).unwrap(),
        scene.map().root().uid
    );

    let err = resolve_node_ref(&scene, &json!({ "path": "Root/Child/Grandchlid" })).unwrap_err();
    assert!(err.message.contains("\"path\""));
    assert!(err.message.contains("Root/Child/Grandchlid"));
    assert!(err.message.contains("did you mean \"Root/Child/Grandchild\""));
    assert_eq!(err.suggestion.as_deref(), Some("Root/Child/Grandchild"));

    let far = resolve_node_ref(&scene, &json!({ "path": "Zzzzzzzzzzzz" })).unwrap_err();
    assert!(!far.message.contains("did you mean"));
    assert!(far.suggestion.is_none());

    let far_uid = resolve_node_ref(&scene, &json!({ "uid": 987654321u64 })).unwrap_err();
    assert!(far_uid.message.contains("\"uid\""));
    assert!(far_uid.message.contains("987654321"));
    assert!(far_uid.suggestion.is_none());
}

#[test]
fn malformed_refs_are_rejected_with_the_valid_forms() {
    let (scene, _, _, _) = make_small_scene();
    for bad in [
        json!("Root/Child"),
        json!(42),
        json!({}),
        json!({ "uid": 1, "path": "Root" }),
        json!({ "uid": -1 }),
        json!({ "uid": "12x" }),
        json!({ "uid": 1.5 }),
        json!({ "path": "" }),
        json!({ "path": 7 }),
    ] {
        let err = resolve_node_ref(&scene, &bad).unwrap_err();
        assert!(
            err.message.contains(&bad.to_string()),
            "expected {} in {}",
            bad,
            err.message
        );
    }
    let err = resolve_node_ref(&scene, &json!("x")).unwrap_err();
    assert!(err.message.contains("{\"uid\""));
}

#[test]
fn json_to_property_value_rejects_bad_values_and_accepts_lenient_forms() {
    let cases = every_field_cases();
    let find_field = |name: &str| -> &FieldSchema {
        &cases.iter().find(|c| c.field.name == name).unwrap().field
    };

    let bad: &[(&str, JsonValue, &str)] = &[
        ("flag", json!(1), "true or false"),
        ("count", json!(1.5), "integer"),
        ("count", json!("3"), "integer"),
        ("speed", json!("fast"), "number"),
        ("label", json!(3), "string"),
        ("size", json!([1, 2, 3]), "[x, y]"),
        ("offset", json!([1, 2]), "[x, y, z]"),
        ("offset", json!([1, 2, "z"]), "[x, y, z]"),
        ("tint", json!([1, 1, 1]), "[r, g, b, a]"),
        ("target", json!(5), "path"),
        ("material", json!({ "res": "assets/x.masset" }), "res://"),
        ("material", json!(5), "res://"),
        ("mode", json!("ludicrus"), "did you mean \"ludicrous\""),
        ("mode", json!(1), "enum"),
        ("ids", json!("x"), "array"),
        ("ids", json!([1, "two"]), "[1]"),
        ("on_hit", json!([["Other", "Door"]]), "call 0"),
    ];
    for (name, val, expect) in bad {
        let err = json_to_property_value(find_field(name), val, None).unwrap_err();
        assert!(
            err.message.contains(&format!("field \"{name}\"")),
            "field {name}: {}",
            err.message
        );
        assert!(
            err.message.contains(expect),
            "field {name}: expected '{expect}' in '{}'",
            err.message
        );
    }

    assert_eq!(
        json_to_property_value(find_field("count"), &json!(3.0), None).unwrap(),
        Value::Int(3)
    );
    assert_eq!(
        json_to_property_value(find_field("speed"), &json!(3), None).unwrap(),
        Value::Float(3.0)
    );
    assert_eq!(
        json_to_property_value(find_field("offset"), &json!({ "vec3": [1, 2, 3] }), None).unwrap(),
        Value::Vec3(Vec3::new(1.0, 2.0, 3.0))
    );
    assert_eq!(
        json_to_property_value(find_field("target"), &json!("Child"), None).unwrap(),
        Value::NodePath("Child".to_owned())
    );
    assert_eq!(
        json_to_property_value(find_field("target"), &JsonValue::Null, None).unwrap(),
        Value::NodePath(String::new())
    );
    assert_eq!(
        json_to_property_value(find_field("material"), &json!(""), None).unwrap(),
        Value::ResourceRef(String::new())
    );
}

#[test]
fn resource_fields_must_exist_in_the_project() {
    let temp = TempDir::new().unwrap();
    fs::create_dir_all(temp.path().join("assets")).unwrap();
    fs::write(temp.path().join("assets").join("white.masset"), "x").unwrap();

    let field = make_field(
        "material",
        FieldType::Resource,
        &Value::ResourceRef(String::new()),
    );
    assert_eq!(
        json_to_property_value(
            &field,
            &json!({ "res": "res://assets/white.masset" }),
            Some(temp.path())
        )
        .unwrap(),
        Value::ResourceRef("res://assets/white.masset".to_owned())
    );

    let err = json_to_property_value(
        &field,
        &json!({ "res": "res://assets/nope.masset" }),
        Some(temp.path()),
    )
    .unwrap_err();
    assert!(err.message.contains("does not exist"));

    assert!(
        json_to_property_value(
            &field,
            &json!({ "res": "res://../outside.masset" }),
            Some(temp.path())
        )
        .is_err()
    );
    assert!(
        json_to_property_value(&field, &json!({ "res": "" }), Some(temp.path())).is_ok()
    );
    assert!(json_to_property_value(&field, &json!({ "res": "res://anything" }), None).is_ok());
}

#[test]
fn real_project_nodes_round_trip_through_the_registry() {
    let fx = RollABallFixture::new();
    let player_uid = resolve_node_ref(&fx.scene, &json!({ "path": "RollABall/Player" })).unwrap();
    assert_eq!(
        resolve_node_ref(&fx.scene, &json!({ "uid": player_uid.to_string() })).unwrap(),
        player_uid
    );
    assert_eq!(
        resolve_node_ref(&fx.scene, &json!({ "path": "Player" })).unwrap(),
        player_uid
    );

    let player = fx.scene.map().find_by_uid(player_uid).unwrap();
    let node: JsonValue =
        serde_json::from_str(&node_to_json(&fx.scene, player, true).to_string()).unwrap();
    assert_eq!(node["path"], "RollABall/Player");
    assert_near_arr(&node["transform"]["position"], &[0.0, 0.5, 0.0], 1e-5);
    assert!(node["components"].as_array().unwrap().len() >= 4);

    let mut checked = 0usize;
    let mut saw_material = false;
    for comp in node["components"].as_array().unwrap() {
        let ctype = comp["type"].as_str().unwrap();
        if ctype == "MeshRenderer" {
            assert_eq!(
                comp["props"]["material"],
                json!({ "res": "res://Content/Assets/player.masset" })
            );
            saw_material = true;
        }
        let Some(info) = fx.schema.find_component(ctype) else {
            continue;
        };
        for (name, val) in comp["props"].as_object().unwrap() {
            let field = info
                .find_field(name)
                .unwrap_or_else(|| panic!("missing field {ctype}.{name}"));
            let back = json_to_property_value(field, val, Some(fx.root())).unwrap();
            let orig = player.find_component(ctype).unwrap().properties.get(name).unwrap();
            assert_eq!(&back, orig, "{ctype}.{name}");
            checked += 1;
        }
    }
    assert!(checked >= 3);
    assert!(saw_material);

    let err = resolve_node_ref(
        &fx.scene,
        &json!({ "path": "RollABall/Pickups/Pickup9" }),
    )
    .unwrap_err();
    assert!(err.suggestion.as_deref().unwrap_or("").contains("Pickup"));
}

// ================================================== scene_read parity tests ===

#[test]
fn editor_state_describes_the_open_project() {
    let mut fx = RollABallFixture::new();
    let state = fx.call("get_editor_state", json!({})).unwrap();

    assert_eq!(state["project"]["name"], "Roll a Ball");
    let canonical_root = fs::canonicalize(fx.root())
        .unwrap()
        .to_string_lossy()
        .replace('\\', "/");
    assert_eq!(state["project"]["root"], canonical_root);
    assert_eq!(state["project"]["main_map"], "res://Content/Maps/main.mmap");
    assert_eq!(state["open_map"]["path"], "res://Content/Maps/main.mmap");
    assert_eq!(state["open_map"]["dirty"], false);
    assert!(state["selection"]["node"].is_null());
    assert!(state["selection"]["asset"].is_null());
    assert_eq!(state["play_session_running"], false);
    assert_eq!(state["rpc"]["read_only"], false);

    let build = &state["build"];
    assert_eq!(build["cpp_active"], true);
    assert_eq!(build["target"], "roll_a_ball");
    assert!(build["editor_version"].is_string());
    assert_eq!(build["build_type"], "debug");
    assert!(build["player_path"].is_string());
    assert!(build["trusted"].is_boolean());
    let cfg = build["configure_command"].as_str().unwrap();
    assert!(cfg.contains(".mercury/cmake"));
    assert!(cfg.contains("-DCMAKE_BUILD_TYPE=Debug"));

    let settings = &state["settings"];
    assert_eq!(settings["name"], "Roll a Ball");
    assert_eq!(settings["physics"]["gravity"].as_array().unwrap().len(), 3);
    assert_eq!(settings["physics"]["tick_rate"], 60);
    assert_eq!(settings["physics"]["queries_hit_triggers"], true);
    assert!(settings["layers"]["names"].as_array().unwrap().len() >= 6);
    assert!(
        settings["tags"]["names"]
            .as_array()
            .unwrap()
            .iter()
            .any(|v| v == "Player")
    );
    assert_eq!(settings["input_actions"], "res://Content/Input/actions.minput");
}

#[test]
fn editor_state_reports_read_only_dirty_selection_camera_and_console() {
    let mut fx = RollABallFixture::new();
    fx.state.read_only = true;
    fx.state.console_errors = 2;
    fx.state.console_warnings = 1;
    fx.state.console_latest_cursor = 42;
    let player_uid = fx.uid_of("Player");
    fx.scene.select(Some(player_uid));
    fx.scene.mark_changed("Edit", false);

    // 3D camera default (yaw 35, pitch -25)
    let mut cam = ViewState::default();
    cam.set_view_2d(true);
    cam.set_view_2d(false);
    fx.state.camera = cam;

    let state = fx.call("get_editor_state", json!({})).unwrap();
    assert_eq!(state["rpc"]["read_only"], true);
    assert_eq!(state["open_map"]["dirty"], true);
    assert_eq!(state["selection"]["node"]["name"], "Player");
    assert_eq!(state["selection"]["node"]["uid"], player_uid);
    assert!(state["selection"]["node"].get("components").is_none());
    assert!(state["selection"]["asset"].is_null());
    assert_eq!(state["console"]["errors"], 2);
    assert_eq!(state["console"]["warnings"], 1);
    assert_eq!(state["console"]["latest_cursor"], 42);
    assert_eq!(state["camera"]["view_2d"], false);
    assert!((state["camera"]["yaw"].as_f64().unwrap() - 35.0).abs() < 0.01);
    assert!((state["camera"]["pitch"].as_f64().unwrap() + 25.0).abs() < 0.01);

    // 2D view zeroes yaw/pitch; selecting asset clears node selection.
    fx.state.camera.set_view_2d(true);
    fx.scene.select_asset("res://assets/player.masset");
    let state2 = fx.call("get_editor_state", json!({})).unwrap();
    assert!(state2["selection"]["node"].is_null());
    assert_eq!(state2["selection"]["asset"], "res://assets/player.masset");
    assert_eq!(state2["camera"]["view_2d"], true);
    assert_eq!(state2["camera"]["yaw"], 0.0);
    assert_eq!(state2["camera"]["pitch"], 0.0);

    // Without a project open, project is null.
    let mut empty_scene = EditorScene::new();
    let schema = test_schema_registry();
    let mut ctx = SceneToolContext::without_project(&mut empty_scene, &schema, "agent");
    let no_proj = dispatch_scene_tool("get_editor_state", &json!({}), &mut ctx).unwrap();
    assert!(no_proj["project"].is_null());
}

#[test]
fn component_schema_lists_looks_up_and_suggests() {
    let mut fx = RollABallFixture::new();
    let all = fx.call("get_component_schema", json!({})).unwrap();
    let rb = all["components"]
        .as_array()
        .unwrap()
        .iter()
        .find(|c| c["name"] == "Rigidbody")
        .expect("Rigidbody in list");
    assert!(rb.get("category").is_some());
    assert_eq!(rb["is_script"], false);
    assert!(rb.get("fields").is_none());
    assert!(
        all["asset_types"]
            .as_array()
            .unwrap()
            .iter()
            .any(|a| a["name"] == "Material")
    );

    let one = fx
        .call("get_component_schema", json!({ "type": "Rigidbody" }))
        .unwrap();
    assert_eq!(one["kind"], "component");
    assert_eq!(one["name"], "Rigidbody");
    let motion = one["fields"]
        .as_array()
        .unwrap()
        .iter()
        .find(|f| f["name"] == "motion_type")
        .unwrap();
    assert_eq!(motion["type"], "enum");
    assert_eq!(motion["enum_values"], json!(["static", "kinematic", "dynamic"]));

    let asset = fx
        .call("get_component_schema", json!({ "type": "Material" }))
        .unwrap();
    assert_eq!(asset["kind"], "asset_type");
    assert!(asset["fields"].is_array());

    let typo = fx
        .call("get_component_schema", json!({ "type": "Rigidbdy" }))
        .unwrap_err();
    assert_eq!(typo.suggestion.as_deref(), Some("Rigidbody"));
    assert!(typo.message.contains("Rigidbdy"));

    let far = fx
        .call("get_component_schema", json!({ "type": "zzzzzzzzzzzz" }))
        .unwrap_err();
    assert!(far.suggestion.is_none());

    assert!(fx.call("get_component_schema", json!({ "type": 3 })).is_err());
}

#[test]
fn find_nodes_filters_limits_and_suggests() {
    let mut fx = RollABallFixture::new();
    let all = fx.call("find_nodes", json!({})).unwrap();
    assert_eq!(all["truncated"], false);
    let names = names_of(&all["nodes"]);
    assert_eq!(names.len(), 19);
    assert_eq!(names[0], "RollABall");
    assert_eq!(names[1], "Camera");
    let pos_walls = names.iter().position(|n| n == "Walls").unwrap();
    let pos_north = names.iter().position(|n| n == "North").unwrap();
    assert!(pos_walls < pos_north);
    assert!(all["nodes"][0].get("components").is_none());
    assert_eq!(all["nodes"][0]["path"], "RollABall");

    // Glob matching
    assert_eq!(
        fx.call("find_nodes", json!({ "name_glob": "Pickup?" }))
            .unwrap()["nodes"]
            .as_array()
            .unwrap()
            .len(),
        9
    );
    assert_eq!(
        fx.call("find_nodes", json!({ "name_glob": "Pickup[0-9]" }))
            .unwrap()["nodes"]
            .as_array()
            .unwrap()
            .len(),
        0
    );
    assert_eq!(
        fx.call("find_nodes", json!({ "name_glob": "pick*" }))
            .unwrap()["nodes"]
            .as_array()
            .unwrap()
            .len(),
        9
    );
    assert_eq!(
        names_of(&fx.call("find_nodes", json!({ "name_glob": "*s" })).unwrap()["nodes"]),
        vec!["Walls", "Pickups"]
    );

    // Component filter
    assert_eq!(
        fx.call("find_nodes", json!({ "component": "Rigidbody" }))
            .unwrap()["nodes"]
            .as_array()
            .unwrap()
            .len(),
        9
    );
    assert_eq!(
        names_of(
            &fx.call("find_nodes", json!({ "component": "PlayerController" }))
                .unwrap()["nodes"]
        ),
        vec!["Player"]
    );
    assert_eq!(
        fx.call("find_nodes", json!({ "component": "Animator" }))
            .unwrap()["nodes"]
            .as_array()
            .unwrap()
            .len(),
        0
    );
    let bad_comp = fx
        .call("find_nodes", json!({ "component": "BoxColider" }))
        .unwrap_err();
    assert_eq!(bad_comp.suggestion.as_deref(), Some("BoxCollider"));

    // Tag filter
    fx.scene.map_mut().find_node_mut("Pickups/Pickup1").unwrap().tag = "Collectible".to_owned();
    fx.scene.map_mut().find_node_mut("Pickups/Pickup2").unwrap().tag = "Collectible".to_owned();
    fx.scene.map_mut().find_node_mut("Player").unwrap().tag = "Player".to_owned();

    assert_eq!(
        names_of(&fx.call("find_nodes", json!({ "tag": "Collectible" })).unwrap()["nodes"]),
        vec!["Pickup1", "Pickup2"]
    );
    assert_eq!(
        names_of(&fx.call("find_nodes", json!({ "tag": "Player" })).unwrap()["nodes"]),
        vec!["Player"]
    );
    assert!(fx.call("find_nodes", json!({ "tag": "collectible" })).is_err());
    let typo_tag = fx.call("find_nodes", json!({ "tag": "Playr" })).unwrap_err();
    assert_eq!(typo_tag.suggestion.as_deref(), Some("Player"));
    assert_eq!(
        fx.call("find_nodes", json!({ "tag": "Respawn" })).unwrap()["nodes"]
            .as_array()
            .unwrap()
            .len(),
        0
    );

    // Path prefix & combined filters
    assert_eq!(
        names_of(
            &fx.call("find_nodes", json!({ "path_prefix": "RollABall/Walls/" }))
                .unwrap()["nodes"]
        ),
        vec!["North", "South", "East", "West"]
    );
    assert_eq!(
        names_of(
            &fx.call(
                "find_nodes",
                json!({
                    "name_glob": "*o*",
                    "component": "BoxCollider",
                    "path_prefix": "RollABall/Walls"
                })
            )
            .unwrap()["nodes"]
        ),
        vec!["North", "South"]
    );

    // Limit & truncation
    let lim3 = fx.call("find_nodes", json!({ "limit": 3 })).unwrap();
    assert_eq!(lim3["nodes"].as_array().unwrap().len(), 3);
    assert_eq!(lim3["truncated"], true);
    let exact9 = fx
        .call("find_nodes", json!({ "name_glob": "Pickup?", "limit": 9 }))
        .unwrap();
    assert_eq!(exact9["nodes"].as_array().unwrap().len(), 9);
    assert_eq!(exact9["truncated"], false);
    let clamped = fx.call("find_nodes", json!({ "limit": 100000 })).unwrap();
    assert_eq!(clamped["nodes"].as_array().unwrap().len(), 19);
    assert_eq!(clamped["truncated"], false);

    // Bad args
    assert!(fx.call("find_nodes", json!({ "limit": 0 })).is_err());
    assert!(fx.call("find_nodes", json!({ "limit": "ten" })).is_err());
    assert!(fx.call("find_nodes", json!({ "name_glob": 5 })).is_err());
    assert!(fx.call("find_nodes", json!({ "tag": [] })).is_err());
}

#[test]
fn get_node_variants_and_errors() {
    let mut fx = RollABallFixture::new();
    let player_uid = fx.uid_of("Player");
    let north_uid = fx.uid_of("Walls/North");

    let by_path = fx
        .call("get_node", json!({ "node": { "path": "RollABall/Player" } }))
        .unwrap();
    assert_eq!(by_path["name"], "Player");
    assert_eq!(by_path["path"], "RollABall/Player");
    assert_eq!(by_path["node_path"], "Player");
    assert_eq!(by_path["uid"], player_uid);
    assert!(has_component(&by_path, "Rigidbody"));
    assert!(has_component(&by_path, "Transform"));
    assert!(by_path.get("children").is_none());

    let by_num = fx
        .call("get_node", json!({ "node": { "uid": north_uid } }))
        .unwrap();
    let by_str = fx
        .call("get_node", json!({ "node": { "uid": north_uid.to_string() } }))
        .unwrap();
    assert_eq!(by_num, by_str);
    assert_eq!(by_num["path"], "RollABall/Walls/North");

    let no_comp = fx
        .call(
            "get_node",
            json!({ "node": { "path": "Player" }, "include_components": false }),
        )
        .unwrap();
    assert!(no_comp.get("components").is_none());
    assert!(no_comp.get("transform").is_some());

    let walls = fx
        .call(
            "get_node",
            json!({
                "node": { "path": "RollABall/Walls" },
                "include_children": true,
                "include_components": false
            }),
        )
        .unwrap();
    assert_eq!(walls["child_count"], 4);
    assert_eq!(
        names_of(&walls["children"]),
        vec!["North", "South", "East", "West"]
    );
    assert_eq!(walls["children"][0]["uid"], north_uid);
    assert_eq!(walls["children"][0].as_object().unwrap().len(), 2);

    let leaf = fx
        .call(
            "get_node",
            json!({ "node": { "path": "Player" }, "include_children": true }),
        )
        .unwrap();
    assert!(leaf["children"].as_array().unwrap().is_empty());

    let err = fx
        .call("get_node", json!({ "node": { "path": "RollABall/Plyer" } }))
        .unwrap_err();
    assert_eq!(err.suggestion.as_deref(), Some("RollABall/Player"));
    assert!(fx.call("get_node", json!({})).is_err());
    assert!(
        fx.call("get_node", json!({ "node": { "uid": 1, "path": "Player" } }))
            .is_err()
    );
    assert!(
        fx.call(
            "get_node",
            json!({ "node": { "path": "Player" }, "include_children": "yes" })
        )
        .is_err()
    );
}

// ================================================= scene_write parity tests ===

#[test]
fn create_adds_node_with_transform_and_components_and_returns_state() {
    let mut fx = RollABallFixture::new();
    let res = fx
        .apply(
            json!([{
                "op": "create",
                "name": "Crate",
                "parent": { "path": "RollABall/Walls" },
                "transform": {
                    "position": [1, 2, 3],
                    "rotation_euler_degrees": [0, 90, 0],
                    "scale": [2, 2, 2]
                },
                "components": [
                    {
                        "type": "MeshRenderer",
                        "props": {
                            "mesh": "sphere",
                            "material": { "res": "res://Content/Assets/wall.masset" }
                        }
                    },
                    { "type": "BoxCollider" }
                ],
                "id": "crate"
            }]),
            None,
            false,
        )
        .unwrap();

    assert_eq!(res["applied"], 1);
    assert_eq!(res["created"][0]["alias"], "crate");
    assert_eq!(res["created"][0]["path"], "RollABall/Walls/Crate");
    assert_eq!(res["created"][0]["op"], 0);
    assert!(res["warnings"].as_array().unwrap().is_empty());

    let node = fx.node_at("RollABall/Walls/Crate").unwrap();
    assert_eq!(node["uid"], res["created"][0]["uid"]);
    assert_near_arr(&node["transform"]["position"], &[1.0, 2.0, 3.0], 1e-3);
    assert_near_arr(&node["transform"]["euler_degrees"], &[0.0, 90.0, 0.0], 1e-3);
    assert_near_arr(&node["transform"]["scale"], &[2.0, 2.0, 2.0], 1e-3);
    let mesh = props_of(&node, "MeshRenderer").unwrap();
    assert_eq!(mesh["mesh"], "sphere");
    assert_eq!(mesh["material"], json!({ "res": "res://Content/Assets/wall.masset" }));
    assert!(has_component(&node, "BoxCollider"));
    assert!(fx.scene.is_dirty());
}

#[test]
fn returns_touched_state_and_omits_when_return_state_false() {
    let mut fx = RollABallFixture::new();
    let res = fx
        .apply(
            json!([
                { "op": "create", "name": "Crate", "id": "crate" },
                { "op": "create", "name": "Temp", "id": "temp" },
                { "op": "set_transform", "node": { "alias": "crate" }, "position": [4, 5, 6] },
                { "op": "add_component", "node": { "alias": "crate" }, "type": "BoxCollider" },
                { "op": "delete", "node": { "alias": "temp" } }
            ]),
            None,
            false,
        )
        .unwrap();
    let nodes = res["nodes"].as_array().unwrap();
    assert_eq!(nodes.len(), 1);
    assert_eq!(nodes[0]["uid"], res["created"][0]["uid"]);
    assert_eq!(nodes[0]["path"], "RollABall/Crate");
    assert_near_arr(&nodes[0]["transform"]["position"], &[4.0, 5.0, 6.0], 1e-3);
    assert!(has_component(&nodes[0], "BoxCollider"));
    assert_eq!(res["deleted"], json!([res["created"][1]["uid"]]));

    let omit = fx
        .call(
            "apply_scene_operations",
            json!({
                "operations": [{ "op": "create", "name": "Crate2" }],
                "return_state": false
            }),
        )
        .unwrap();
    assert!(omit.get("nodes").is_none());
    assert!(omit.get("deleted").is_none());

    assert!(
        fx.call(
            "apply_scene_operations",
            json!({
                "operations": [{ "op": "create", "name": "B" }],
                "return_state": "yes"
            })
        )
        .is_err()
    );
}

#[test]
fn create_defaults_to_root_renames_duplicates_and_handles_quaternions() {
    let mut fx = RollABallFixture::new();
    let res = fx
        .apply(
            json!([
                { "op": "create", "name": "Walls" },
                { "op": "create", "name": "a/b" }
            ]),
            None,
            false,
        )
        .unwrap();
    assert_eq!(res["created"][0]["path"], "RollABall/Walls2");
    assert_eq!(res["created"][1]["path"], "RollABall/ab");
    assert_eq!(res["warnings"].as_array().unwrap().len(), 2);
    let node = fx.node_at("RollABall/Walls2").unwrap();
    assert!(props_of(&node, "Transform").unwrap().as_object().unwrap().is_empty());

    let half = 0.5_f32.sqrt();
    let qres = fx
        .apply(
            json!([{
                "op": "create",
                "name": "Turned",
                "transform": { "rotation_quat": [0.0, half, 0.0, half] }
            }]),
            None,
            false,
        )
        .unwrap();
    assert_eq!(qres["applied"], 1);
    let turned = fx.node_at("RollABall/Turned").unwrap();
    assert_near_arr(&turned["transform"]["euler_degrees"], &[0.0, 90.0, 0.0], 1e-2);
    assert_near_arr(&turned["transform"]["rotation"], &[0.0, half, 0.0, half], 1e-3);

    let both = fx
        .apply(
            json!([{
                "op": "set_transform",
                "node": { "path": "RollABall/Turned" },
                "rotation_quat": [0, 0, 0, 1],
                "rotation_euler_degrees": [0, 0, 0]
            }]),
            None,
            false,
        )
        .unwrap_err();
    assert!(both.message.contains("operations[0]"));

    let zero = fx
        .apply(
            json!([{
                "op": "set_transform",
                "node": { "path": "RollABall/Turned" },
                "rotation_quat": [0, 0, 0, 0]
            }]),
            None,
            false,
        )
        .unwrap_err();
    assert!(zero.message.contains("all zeros"));
}

#[test]
fn undo_redo_batch_coalescing_and_per_client_session_revert() {
    let mut fx = RollABallFixture::new();
    let before = fx.map_text();
    assert!(!fx.scene.can_undo());

    let nothing = fx.call("undo", json!({})).unwrap();
    assert_eq!(nothing["undone"], false);
    assert_eq!(nothing["can_undo"], false);
    assert_eq!(nothing["can_redo"], false);
    assert_eq!(fx.call("redo", json!({})).unwrap()["redone"], false);

    // Multi-op batch is ONE undo step tagged with client_id.
    fx.client_id = "claude-agent".to_owned();
    fx.apply(
        json!([
            { "op": "create", "name": "A", "id": "a" },
            { "op": "create", "name": "B", "parent": { "alias": "a" } },
            { "op": "set_transform", "node": { "path": "RollABall/Player" }, "position": [5, 5, 5] },
            { "op": "delete", "node": { "path": "RollABall/Pickups/Pickup1" } },
            { "op": "add_component", "node": { "path": "RollABall/Walls" }, "type": "Rigidbody" }
        ]),
        None,
        false,
    )
    .unwrap();
    assert_eq!(fx.scene.undo_stack().last_undo_source(), Some("claude-agent"));
    let after = fx.map_text();
    assert_ne!(before, after);

    let undone = fx.call("undo", json!({})).unwrap();
    assert_eq!(undone["undone"], true);
    assert_eq!(undone["can_undo"], false);
    assert_eq!(undone["can_redo"], true);
    assert_eq!(fx.map_text(), before);

    let redone = fx.call("redo", json!({})).unwrap();
    assert_eq!(redone["redone"], true);
    assert_eq!(redone["can_undo"], true);
    assert_eq!(redone["can_redo"], false);
    assert_eq!(fx.map_text(), after);

    // Batch does not merge into an open coalesced UI drag edit.
    let mut fx2 = RollABallFixture::new();
    let original = fx2.map_text();
    let player_uid = fx2.uid_of("Player");
    fx2.scene.with_edit_source(HUMAN_SOURCE, |s| {
        s.map_mut()
            .find_by_uid_mut(player_uid)
            .unwrap()
            .find_component_mut("Transform")
            .unwrap()
            .properties
            .set("position", Vec3::new(9.0, 9.0, 9.0));
        s.mark_changed("Drag player", true);
    });
    let dragged = fx2.map_text();

    fx2.client_id = "agent-x".to_owned();
    fx2.apply(json!([{ "op": "create", "name": "N1" }]), None, false)
        .unwrap();
    fx2.apply(json!([{ "op": "create", "name": "N2" }]), None, false)
        .unwrap();

    // Per-client session revert undoes both trailing agent-x batches back to `dragged`,
    // without touching the earlier human edit!
    let reverted = fx2
        .call("undo", json!({ "revert_session": true }))
        .unwrap();
    assert_eq!(reverted["undone"], true);
    assert_eq!(reverted["steps_reverted"], 2);
    assert_eq!(reverted["client"], "agent-x");
    assert_eq!(fx2.map_text(), dragged);

    // Redo 2 steps via `steps: 2`
    let redone2 = fx2.call("redo", json!({ "steps": 2 })).unwrap();
    assert_eq!(redone2["redone"], true);
    assert_eq!(redone2["steps_redone"], 2);
    assert!(fx2.node_at("RollABall/N2").is_some());

    // Now make a human edit after the agent's edits: session revert must refuse!
    fx2.scene.with_edit_source(HUMAN_SOURCE, |s| {
        s.create_node(None, "HumanNode");
    });
    let refused = fx2
        .call("undo", json!({ "revert_session": true }))
        .unwrap_err();
    assert!(refused.message.contains("human edit"));

    // Undo everything step by step back to original.
    fx2.call("undo", json!({ "steps": 4 })).unwrap();
    assert_eq!(fx2.map_text(), original);
}

#[test]
fn atomicity_static_and_runtime_rollback_and_multi_error_collection() {
    let mut fx = RollABallFixture::new();
    let before = fx.map_text();
    let map_rev = fx.scene.map_revision();
    let hier_rev = fx.scene.hierarchy_revision();

    // Static error applies nothing.
    let err = fx
        .apply(
            json!([
                { "op": "create", "name": "Fine" },
                { "op": "set_transform", "node": { "path": "RollABall/Player" }, "position": [1, 1, 1] },
                { "op": "add_component", "node": { "path": "RollABall/Player" }, "type": "Rigidbdy" }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert!(err.message.contains("operations[2]"));
    assert_eq!(err.suggestion.as_deref(), Some("Rigidbody"));
    assert_eq!(err.operation, Some(2));
    assert_eq!(fx.map_text(), before);
    assert!(!fx.scene.is_dirty());
    assert!(!fx.scene.can_undo());
    assert_eq!(fx.scene.map_revision(), map_rev);
    assert_eq!(fx.scene.hierarchy_revision(), hier_rev);

    // Multiple static errors are all reported together.
    let multi = fx
        .apply(
            json!([
                { "op": "create", "name": "Fine" },
                { "op": "add_component", "node": { "path": "RollABall/Player" }, "type": "Rigidbdy" },
                { "op": "set_property", "node": { "path": "RollABall/Player" }, "component": "Transform", "field": "nope", "value": 1 },
                { "op": "create", "name": "Bad", "components": [{ "type": "MeshRendrer" }] }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert!(multi.message.contains("operations[1] (add_component)"));
    assert_eq!(multi.suggestion.as_deref(), Some("Rigidbody"));
    assert_eq!(multi.errors.len(), 3);
    for (idx, e) in multi.errors.iter().enumerate() {
        assert_eq!(e["op"], idx + 1);
        assert_eq!(e["index"], idx + 1);
    }

    // Broken op still publishes its alias so later ops do not cascade.
    let broken_alias = fx
        .apply(
            json!([
                { "op": "create", "name": "Crate", "id": "crate", "components": [{ "type": "NoSuchComponent" }] },
                { "op": "set_transform", "node": { "alias": "crate" }, "position": [1, 1, 1] }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert_eq!(broken_alias.errors.len(), 1);
    assert_eq!(broken_alias.errors[0]["op"], 0);
    assert!(!broken_alias.errors[0]["error"].as_str().unwrap().contains("is not defined"));

    // Runtime failure during pass 2 rolls back the map byte-identically and preserves UIDs.
    fx.apply(json!([{ "op": "create", "name": "Prior" }]), None, false)
        .unwrap();
    let before2 = fx.map_text();
    let player_uid = fx.uid_of("Player");
    let map_rev2 = fx.scene.map_revision();
    let hier_rev2 = fx.scene.hierarchy_revision();

    let runtime_err = fx
        .apply(
            json!([
                { "op": "create", "name": "Temp", "id": "t" },
                { "op": "set_transform", "node": { "path": "RollABall/Player" }, "position": [7, 7, 7] },
                { "op": "delete", "node": { "path": "RollABall/Pickups/Pickup2" } },
                { "op": "reparent", "node": { "path": "RollABall/Walls" }, "new_parent": { "path": "RollABall/Walls/North" } }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert!(runtime_err.message.contains("operations[3] (reparent)"));
    assert_eq!(fx.map_text(), before2);
    assert_eq!(fx.uid_of("Player"), player_uid);
    assert_eq!(fx.scene.map_revision(), map_rev2);
    assert_eq!(fx.scene.hierarchy_revision(), hier_rev2);

    fx.scene.undo();
    assert!(fx.node_at("RollABall/Prior").is_none());
    assert!(!fx.scene.can_undo());
}

#[test]
fn aliases_and_alias_mistakes() {
    let mut fx = RollABallFixture::new();
    let res = fx
        .apply(
            json!([
                { "op": "create", "name": "Group", "id": "group" },
                { "op": "create", "name": "Child", "parent": { "alias": "group" }, "id": "child" },
                { "op": "add_component", "node": { "alias": "child" }, "type": "MeshRenderer", "props": { "mesh": "capsule" } },
                { "op": "set_property", "node": { "alias": "child" }, "component": "MeshRenderer", "field": "visible", "value": false },
                { "op": "set_transform", "node": { "alias": "group" }, "position": [0, 4, 0] }
            ]),
            Some(json!({ "alias": "child" })),
            false,
        )
        .unwrap();
    assert_eq!(res["created"][0]["alias"], "group");
    assert_eq!(res["created"][1]["alias"], "child");
    assert_eq!(res["created"][1]["path"], "RollABall/Group/Child");
    let child = fx.node_at("RollABall/Group/Child").unwrap();
    assert_eq!(props_of(&child, "MeshRenderer").unwrap()["mesh"], "capsule");
    assert_eq!(props_of(&child, "MeshRenderer").unwrap()["visible"], false);
    assert_eq!(fx.scene.selected_uid(), child["uid"].as_u64().unwrap());
    assert_eq!(res["selected"], child["uid"]);

    // Used before defined
    let late = fx
        .apply(
            json!([
                { "op": "delete", "node": { "alias": "late" } },
                { "op": "create", "name": "X", "id": "late" }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert!(late.message.contains("operations[0]"));
    assert!(late.message.contains("alias \"late\""));

    // Typo suggests
    let typo = fx
        .apply(
            json!([
                { "op": "create", "name": "X", "id": "crate" },
                { "op": "delete", "node": { "alias": "crat" } }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert_eq!(typo.suggestion.as_deref(), Some("crate"));

    // Duplicate alias
    let dup = fx
        .apply(
            json!([
                { "op": "create", "name": "X", "id": "same" },
                { "op": "create", "name": "Y", "id": "same" }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert!(dup.message.contains("operations[1]"));

    // Alias deleted by earlier op
    let del_alias = fx
        .apply(
            json!([
                { "op": "create", "name": "X", "id": "x" },
                { "op": "delete", "node": { "alias": "x" } },
                { "op": "set_transform", "node": { "alias": "x" }, "position": [1, 1, 1] }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert!(del_alias.message.contains("operations[2]"));
}

#[test]
fn dry_run_shape_unknown_uid_and_pass2_resolution_difference() {
    let mut fx = RollABallFixture::new();
    let before = fx.map_text();
    let map_rev = fx.scene.map_revision();
    let hier_rev = fx.scene.hierarchy_revision();

    let ops = json!([
        { "op": "create", "name": "Group", "id": "group" },
        { "op": "create", "name": "Child", "parent": { "alias": "group" }, "id": "child" },
        { "op": "set_transform", "node": { "path": "RollABall/Player" }, "position": [5, 5, 5] }
    ]);
    let dry = fx.apply(ops.clone(), None, true).unwrap();
    let keys: BTreeSet<&str> = dry
        .as_object()
        .unwrap()
        .keys()
        .map(String::as_str)
        .collect();
    assert_eq!(
        keys,
        BTreeSet::from([
            "dry_run",
            "valid",
            "applied",
            "would_apply",
            "created",
            "warnings",
            "errors"
        ])
    );
    assert_eq!(dry["dry_run"], true);
    assert_eq!(dry["valid"], true);
    assert_eq!(dry["applied"], 0);
    assert_eq!(dry["would_apply"], 3);
    assert_eq!(dry["created"].as_array().unwrap().len(), 2);
    assert_eq!(dry["created"][0]["uid"], "<pending>");
    assert_eq!(dry["created"][0]["path"], "<pending>");
    assert_eq!(dry["created"][0]["alias"], "group");
    assert_eq!(fx.map_text(), before);
    assert!(!fx.scene.is_dirty());
    assert_eq!(fx.scene.map_revision(), map_rev);
    assert_eq!(fx.scene.hierarchy_revision(), hier_rev);

    let real = fx.apply(ops, None, false).unwrap();
    assert_eq!(dry["would_apply"], real["applied"]);
    assert_eq!(
        dry["created"].as_array().unwrap().len(),
        real["created"].as_array().unwrap().len()
    );

    // Dry run catches unknown UID without touching map.
    let bad_uid = fx
        .apply(
            json!([
                { "op": "create", "name": "Fine" },
                { "op": "set_transform", "node": { "uid": 999999999 }, "position": [0, 0, 0] }
            ]),
            None,
            true,
        )
        .unwrap();
    assert_eq!(bad_uid["valid"], false);
    assert_eq!(bad_uid["errors"].as_array().unwrap().len(), 1);
    assert!(
        bad_uid["errors"][0]["error"]
            .as_str()
            .unwrap()
            .contains("no node has uid 999999999")
    );

    // Real apply resolves a path created/moved by an earlier op, while dry_run checks pre-batch.
    let seq_ops = json!([
        { "op": "create", "name": "B" },
        { "op": "set_property", "node": { "path": "RollABall/B" }, "component": "Transform", "field": "position", "value": [1, 2, 3] }
    ]);
    let dry_seq = fx.apply(seq_ops.clone(), None, true).unwrap();
    assert_eq!(dry_seq["valid"], false);
    assert_eq!(dry_seq["errors"][0]["op"], 1);
    let real_seq = fx.apply(seq_ops, None, false).unwrap();
    assert_eq!(real_seq["applied"], 2);
    assert_near_arr(
        &fx.node_at("RollABall/B").unwrap()["transform"]["position"],
        &[1.0, 2.0, 3.0],
        1e-3,
    );

    let move_ops = json!([
        { "op": "create", "name": "Y", "id": "y" },
        { "op": "reparent", "node": { "path": "RollABall/Player" }, "new_parent": { "alias": "y" } },
        { "op": "set_property", "node": { "path": "RollABall/Y/Player" }, "component": "Transform", "field": "position", "value": [1, 2, 3] }
    ]);
    let dry_move = fx.apply(move_ops.clone(), None, true).unwrap();
    assert_eq!(dry_move["valid"], false);
    assert_eq!(dry_move["errors"][0]["op"], 2);
    let real_move = fx.apply(move_ops, None, false).unwrap();
    assert_eq!(real_move["applied"], 3);
    assert_near_arr(
        &fx.node_at("RollABall/Y/Player").unwrap()["transform"]["position"],
        &[1.0, 2.0, 3.0],
        1e-3,
    );
}

#[test]
fn set_property_takes_every_field_type_and_drops_defaults() {
    let mut fx = RollABallFixture::new();
    let cases = every_field_cases();
    fx.schema.register_component(ComponentSchema {
        name: "RpcEveryField".to_owned(),
        category: "Scripts".to_owned(),
        description: String::new(),
        is_script: true,
        removable: true,
        fields: cases.iter().map(|c| c.field.clone()).collect(),
        methods: Vec::new(),
        from_schema: false,
    });

    let target = json!({ "path": "RollABall/Walls" });
    fx.apply(
        json!([{ "op": "add_component", "node": target, "type": "RpcEveryField" }]),
        None,
        false,
    )
    .unwrap();

    let ops: Vec<JsonValue> = cases
        .iter()
        .map(|c| {
            json!({
                "op": "set_property",
                "node": target,
                "component": "RpcEveryField",
                "field": c.field.name,
                "value": c.json_value
            })
        })
        .collect();
    fx.apply(JsonValue::Array(ops), None, false).unwrap();

    let props = props_of(&fx.node_at("RollABall/Walls").unwrap(), "RpcEveryField").unwrap();
    for c in &cases {
        assert_eq!(props[&c.field.name], c.json_value, "field {}", c.field.name);
    }

    // Undo reverts only the set_property batch, keeping add_component.
    fx.scene.undo();
    assert!(
        props_of(&fx.node_at("RollABall/Walls").unwrap(), "RpcEveryField")
            .unwrap()
            .as_object()
            .unwrap()
            .is_empty()
    );

    // Setting back to default removes the stored property.
    fx.apply(
        json!([
            { "op": "set_property", "node": target, "component": "RpcEveryField", "field": "count", "value": 4 },
            { "op": "set_property", "node": target, "component": "RpcEveryField", "field": "count", "value": 0 }
        ]),
        None,
        false,
    )
    .unwrap();
    assert!(
        props_of(&fx.node_at("RollABall/Walls").unwrap(), "RpcEveryField")
            .unwrap()
            .get("count")
            .is_none()
    );
}

#[test]
fn extended_ops_and_set_properties_coercion_work_atomically() {
    let mut fx = RollABallFixture::new();
    let res = fx
        .apply(
            json!([
                { "op": "create_node", "name": "Hero", "id": "hero", "components": [{ "type": "Rigidbody" }] },
                { "op": "set_tag", "node": { "alias": "hero" }, "tag": "Player" },
                { "op": "set_layer", "node": { "alias": "hero" }, "layer": 5 },
                { "op": "set_active", "node": { "alias": "hero" }, "active": false },
                {
                    "op": "set_properties",
                    "node": { "alias": "hero" },
                    "component": "Rigidbody",
                    "props": { "mass": 4, "use_gravity": false, "motion_type": "kinematic" }
                },
                { "op": "duplicate_node", "node": { "alias": "hero" }, "name": "HeroClone", "id": "clone" },
                { "op": "rename_node", "node": { "alias": "clone" }, "name": "Sidekick" },
                { "op": "reparent_node", "node": { "alias": "clone" }, "new_parent": { "path": "RollABall/Walls" } },
                { "op": "create_node", "name": "Disposable", "id": "disp" },
                { "op": "delete_node", "node": { "alias": "disp" } }
            ]),
            None,
            false,
        )
        .unwrap();

    assert_eq!(res["applied"], 10);
    let hero = fx.scene.map().find_node("Hero").unwrap();
    assert_eq!(hero.tag, "Player");
    assert_eq!(hero.layer, 5);
    assert!(!hero.active);
    let rb = hero.find_component("Rigidbody").unwrap();
    assert_eq!(rb.properties.get("mass"), Some(&Value::Float(4.0)));
    assert_eq!(rb.properties.get("use_gravity"), Some(&Value::Bool(false)));
    assert_eq!(
        rb.properties.get("motion_type"),
        Some(&Value::String("kinematic".to_owned()))
    );

    let sidekick = fx.scene.map().find_node("Walls/Sidekick").unwrap();
    assert_eq!(sidekick.tag, "Player");
    assert_eq!(sidekick.layer, 5);
    assert!(fx.scene.map().find_node("Disposable").is_none());

    // Verify coerced post-state in `nodes`.
    let hero_json = res["nodes"]
        .as_array()
        .unwrap()
        .iter()
        .find(|n| n["name"] == "Hero")
        .unwrap();
    assert_eq!(props_of(hero_json, "Rigidbody").unwrap()["mass"], json!(4.0));
}

#[test]
fn bad_values_unknown_names_and_malformed_batches_are_refused() {
    let mut fx = RollABallFixture::new();
    let before = fx.map_text();
    let player = json!({ "path": "RollABall/Player" });

    let bad_vals: &[(&str, &str, JsonValue, &str)] = &[
        ("Rigidbody", "mass", json!("heavy"), "expected a finite number"),
        ("Rigidbody", "use_gravity", json!(1), "expected true or false"),
        ("MeshRenderer", "mesh", json!("spere"), "did you mean"),
        ("MeshRenderer", "color", json!([1, 2]), "[r, g, b, a]"),
        ("MeshRenderer", "material", json!({ "res": "res://nope.masset" }), "does not exist"),
        ("Transform", "position", json!([1, 2]), "[x, y, z]"),
    ];
    for (comp, field, val, expect) in bad_vals {
        let err = fx
            .apply(
                json!([
                    { "op": "set_transform", "node": player, "position": [1, 1, 1] },
                    { "op": "set_property", "node": player, "component": comp, "field": field, "value": val }
                ]),
                None,
                false,
            )
            .unwrap_err();
        assert!(err.message.contains("operations[1] (set_property)"));
        assert!(err.message.contains(field));
        assert!(err.message.contains(expect), "got: {}", err.message);
        assert_eq!(fx.map_text(), before);
    }

    let ok_op = json!({ "op": "create", "name": "Ok" });
    let suggestions: Vec<(JsonValue, &str)> = vec![
        (json!({ "op": "add_component", "node": player, "type": "Rigidbdy" }), "Rigidbody"),
        (json!({ "op": "create", "name": "N", "components": [{ "type": "MeshRendrer" }] }), "MeshRenderer"),
        (json!({ "op": "set_property", "node": player, "component": "Rigidbody", "field": "mas", "value": 2 }), "mass"),
        (json!({ "op": "add_component", "node": player, "type": "Rigidbody", "props": { "gravity_facto": 2 } }), "gravity_factor"),
        (json!({ "op": "delete", "node": { "path": "RollABall/Pickups/Pickup" } }), "RollABall/Pickups/Pickup1"),
        (json!({ "op": "set_transform", "node": { "path": "RollABall/Plyer" }, "position": [0, 0, 0] }), "RollABall/Player"),
        (json!({ "op": "reparent", "node": player, "new_parent": { "path": "RollABall/Wals" } }), "RollABall/Walls"),
        (json!({ "op": "creat", "name": "N" }), "create"),
        (json!({ "op": "create", "name": "N", "paret": player }), "parent"),
        (json!({ "op": "set_property", "node": player, "component": "Rigidbdy", "field": "mass", "value": 2 }), "Rigidbody"),
        (json!({ "op": "remove_component", "node": player, "type": "Rigidbdy" }), "Rigidbody"),
    ];
    for (op, expected_sug) in suggestions {
        let err = fx.apply(json!([ok_op, op]), None, false).unwrap_err();
        assert!(err.message.contains("operations[1]"), "got: {}", err.message);
        assert_eq!(
            err.suggestion.as_deref(),
            Some(expected_sug),
            "op={op:?} err={}",
            err.message
        );
        assert_eq!(fx.map_text(), before);
    }

    // Malformed batches
    assert!(fx.call("apply_scene_operations", json!({})).is_err());
    assert!(fx.call("apply_scene_operations", json!({ "operations": [] })).is_err());
    assert!(fx.call("apply_scene_operations", json!({ "operations": "create" })).is_err());
    let bad_key = fx
        .call(
            "apply_scene_operations",
            json!({
                "operations": [{ "op": "create", "name": "A" }],
                "selct": { "path": "RollABall" }
            }),
        )
        .unwrap_err();
    assert_eq!(bad_key.suggestion.as_deref(), Some("select"));

    let many: Vec<JsonValue> = (0..1001)
        .map(|_| json!({ "op": "create", "name": "N" }))
        .collect();
    let too_many = fx.apply(JsonValue::Array(many), None, false).unwrap_err();
    assert!(too_many.message.contains("1000"));
}

#[test]
fn delete_components_reparent_and_prefab_instantiation() {
    let mut fx = RollABallFixture::new();

    // Delete clears deleted selection & refuses root.
    let north_uid = fx.uid_of("Walls/North");
    fx.scene.select(Some(north_uid));
    fx.apply(
        json!([{ "op": "delete", "node": { "path": "RollABall/Walls" } }]),
        None,
        false,
    )
    .unwrap();
    assert!(fx.node_at("RollABall/Walls").is_none());
    assert!(fx.node_at("RollABall/Walls/North").is_none());
    assert_eq!(fx.scene.selected_uid(), 0);
    let del_root = fx
        .apply(
            json!([{ "op": "delete", "node": { "path": "RollABall" } }]),
            None,
            false,
        )
        .unwrap_err();
    assert!(del_root.message.contains("root"));

    // Add / remove components & refuse Transform removal.
    let mut fx = RollABallFixture::new();
    let walls = json!({ "path": "RollABall/Walls" });
    fx.apply(
        json!([{
            "op": "add_component",
            "node": walls,
            "type": "Rigidbody",
            "props": { "mass": 5.0, "use_gravity": false }
        }]),
        None,
        false,
    )
    .unwrap();
    let rb = props_of(&fx.node_at("RollABall/Walls").unwrap(), "Rigidbody").unwrap();
    assert_eq!(rb["mass"], 5.0);
    assert_eq!(rb["use_gravity"], false);
    assert!(
        fx.apply(
            json!([{ "op": "add_component", "node": walls, "type": "Rigidbody" }]),
            None,
            false
        )
        .unwrap_err()
        .message
        .contains("already has")
    );
    fx.apply(
        json!([{ "op": "remove_component", "node": walls, "type": "Rigidbody" }]),
        None,
        false,
    )
    .unwrap();
    assert!(!has_component(&fx.node_at("RollABall/Walls").unwrap(), "Rigidbody"));
    assert!(
        fx.apply(
            json!([{ "op": "remove_component", "node": walls, "type": "Transform" }]),
            None,
            false
        )
        .unwrap_err()
        .message
        .contains("cannot be removed")
    );

    // Reparent keeping world transform vs local transform + collision & cycle refusal.
    fx.apply(
        json!([
            { "op": "create", "name": "Pivot", "transform": { "position": [10, 0, 0], "rotation_euler_degrees": [0, 90, 0], "scale": [2, 2, 2] } },
            { "op": "create", "name": "Thing", "transform": { "position": [1, 2, 3], "rotation_euler_degrees": [0, 30, 0], "scale": [1, 1, 1] } }
        ]),
        None,
        false,
    )
    .unwrap();
    let before_world = world_of(&fx, "RollABall/Thing");
    fx.apply(
        json!([{ "op": "reparent", "node": { "path": "RollABall/Thing" }, "new_parent": { "path": "RollABall/Pivot" } }]),
        None,
        false,
    )
    .unwrap();
    let after_world = world_of(&fx, "RollABall/Pivot/Thing");
    assert!((after_world.position - before_world.position).length() < 1e-3);
    assert!((after_world.scale - before_world.scale).length() < 1e-3);
    assert!(after_world.rotation.dot(before_world.rotation).abs() > 1.0 - 1e-4);

    fx.scene.undo();
    fx.apply(
        json!([{
            "op": "reparent",
            "node": { "path": "RollABall/Thing" },
            "new_parent": { "path": "RollABall/Pivot" },
            "keep_world_transform": false
        }]),
        None,
        false,
    )
    .unwrap();
    assert_near_arr(
        &fx.node_at("RollABall/Pivot/Thing").unwrap()["transform"]["position"],
        &[1.0, 2.0, 3.0],
        1e-3,
    );

    // Name collision on reparent warns; cycles & root reparent fail.
    fx.apply(json!([{ "op": "create", "name": "North" }]), None, false)
        .unwrap();
    let rep_col = fx
        .apply(
            json!([{ "op": "reparent", "node": { "path": "RollABall/North" }, "new_parent": { "path": "RollABall/Walls" } }]),
            None,
            false,
        )
        .unwrap();
    assert!(fx.node_at("RollABall/Walls/North2").is_some());
    assert_eq!(rep_col["warnings"].as_array().unwrap().len(), 1);
    assert!(
        fx.apply(
            json!([{ "op": "reparent", "node": { "path": "RollABall/Walls" }, "new_parent": { "path": "RollABall/Walls" } }]),
            None,
            false
        )
        .is_err()
    );
    assert!(
        fx.apply(
            json!([{ "op": "reparent", "node": { "path": "RollABall" }, "new_parent": { "path": "RollABall/Walls" } }]),
            None,
            false
        )
        .is_err()
    );

    // Instantiate prefab & file checks.
    fx.write_prefab("crate.mprefab", CRATE_PREFAB);
    let inst = fx
        .apply(
            json!([
                {
                    "op": "instantiate_prefab",
                    "prefab": "res://prefabs/crate.mprefab",
                    "parent": { "path": "RollABall/Walls" },
                    "transform": { "position": [4, 0, 4] },
                    "id": "first"
                },
                {
                    "op": "instantiate_prefab",
                    "prefab": "res://prefabs/crate.mprefab",
                    "name": "Second"
                },
                {
                    "op": "set_transform",
                    "node": { "alias": "first" },
                    "scale": [2, 2, 2]
                }
            ]),
            None,
            false,
        )
        .unwrap();
    assert_eq!(inst["created"][0]["path"], "RollABall/Walls/crate");
    assert_eq!(inst["created"][1]["path"], "RollABall/Second");
    let cnode = fx.scene.map().find_node("Walls/crate").unwrap();
    assert_eq!(cnode.prefab, "res://prefabs/crate.mprefab");
    assert_eq!(cnode.children[0].name, "Lid");
    assert!(cnode.children[0].from_prefab);
    assert_near_arr(
        &fx.node_at("RollABall/Walls/crate").unwrap()["transform"]["position"],
        &[4.0, 0.0, 4.0],
        1e-3,
    );
    assert_near_arr(
        &fx.node_at("RollABall/Second").unwrap()["transform"]["position"],
        &[1.0, 0.0, 0.0],
        1e-3,
    );
    assert!(fx.map_text().contains("res://prefabs/crate.mprefab"));

    // Prefab typo suggests & broken prefab fails.
    let ptypo = fx
        .apply(
            json!([
                { "op": "create", "name": "Ok" },
                { "op": "instantiate_prefab", "prefab": "res://prefabs/crat.mprefab" }
            ]),
            None,
            false,
        )
        .unwrap_err();
    assert_eq!(ptypo.suggestion.as_deref(), Some("res://prefabs/crate.mprefab"));
    fx.write_prefab("broken.mprefab", "this is [not valid");
    let pbroken = fx
        .apply(
            json!([{ "op": "instantiate_prefab", "prefab": "res://prefabs/broken.mprefab" }]),
            None,
            false,
        )
        .unwrap_err();
    assert!(pbroken.message.contains("could not be loaded"));
}

#[test]
fn select_node_save_map_revisions_and_script_schema_refresh() {
    let mut fx = RollABallFixture::new();

    // select_node
    let sel = fx
        .call("select_node", json!({ "node": { "path": "RollABall/Player" } }))
        .unwrap();
    assert_eq!(sel["selected"]["path"], "RollABall/Player");
    assert_eq!(fx.scene.selected_uid(), sel["selected"]["uid"].as_u64().unwrap());
    assert!(!fx.scene.can_undo());
    let sel_err = fx
        .call("select_node", json!({ "node": { "path": "RollABall/Plyer" } }))
        .unwrap_err();
    assert_eq!(sel_err.suggestion.as_deref(), Some("RollABall/Player"));

    // Unknown select in batch aborts batch atomically.
    let before = fx.map_text();
    let bad_sel = fx
        .apply(
            json!([{ "op": "create", "name": "A" }]),
            Some(json!({ "path": "RollABall/Nope" })),
            false,
        )
        .unwrap_err();
    assert!(bad_sel.message.contains("select"));
    assert_eq!(fx.map_text(), before);

    // Applied batch bumps revisions + save_map writes and verifies readback.
    let mrev = fx.scene.map_revision();
    let hrev = fx.scene.hierarchy_revision();
    fx.apply(json!([{ "op": "create", "name": "Saved" }]), None, false)
        .unwrap();
    assert!(fx.scene.map_revision() > mrev);
    assert!(fx.scene.hierarchy_revision() > hrev);
    assert!(fx.scene.is_dirty());

    let saved = fx.call("save_map", json!({})).unwrap();
    assert_eq!(saved["path"], "res://Content/Maps/main.mmap");
    assert_eq!(saved["verified"], true);
    assert!(saved["bytes"].as_u64().unwrap() > 0);
    assert!(!fx.scene.is_dirty());
    assert!(fx.scene.can_undo());
    let disk_text = fs::read_to_string(fx.root().join("Content/Maps/main.mmap")).unwrap();
    assert!(disk_text.contains("name = \"Saved\""));

    // External .mercury/scripts.mschema is picked up automatically.
    let mschema = fx.root().join(".mercury").join("scripts.mschema");
    fs::create_dir_all(mschema.parent().unwrap()).unwrap();
    fs::write(
        &mschema,
        "[mschema]\nformat = 2\n\n[[script]]\nname = \"ExternalScript\"\n",
    )
    .unwrap();
    fx.apply(
        json!([{
            "op": "create",
            "name": "Scripted",
            "components": [{ "type": "ExternalScript" }]
        }]),
        None,
        false,
    )
    .unwrap();
    assert!(has_component(&fx.node_at("RollABall/Scripted").unwrap(), "ExternalScript"));
}

#[test]
fn place_op_ground_snap_on_node_facing_and_avoid_overlap() {
    let mut fx = RollABallFixture::new();
    let res = fx
        .apply(
            json!([
                {
                    "op": "create",
                    "id": "floor",
                    "name": "TestFloor",
                    "transform": { "position": [0.0, -1.0, 0.0] },
                    "components": [{ "type": "BoxCollider", "props": { "size": [20.0, 2.0, 20.0] } }]
                },
                {
                    "op": "create",
                    "id": "crateA",
                    "name": "CrateA",
                    "transform": { "position": [2.0, 5.0, 2.0] },
                    "components": [{ "type": "BoxCollider", "props": { "size": [1.0, 1.0, 1.0] } }]
                },
                { "op": "place", "node": { "alias": "crateA" }, "on": "ground" },
                {
                    "op": "create",
                    "id": "crateB",
                    "name": "CrateB",
                    "transform": { "position": [2.6, 5.0, 2.0] },
                    "components": [{ "type": "BoxCollider", "props": { "size": [1.0, 1.0, 1.0] } }]
                },
                { "op": "place", "node": { "alias": "crateB" }, "on": "ground", "avoid_overlap": true },
                {
                    "op": "create",
                    "id": "topBox",
                    "name": "TopBox",
                    "components": [{ "type": "BoxCollider", "props": { "size": [0.5, 1.0, 0.5] } }]
                },
                {
                    "op": "place",
                    "node": { "alias": "topBox" },
                    "on": { "alias": "crateA" },
                    "offset": [0.0, 0.25, 0.0],
                    "face": [9.0, 1.75, 2.0]
                }
            ]),
            None,
            false,
        )
        .unwrap();
    assert_eq!(res["applied"], 7);

    let crate_a_pos = props_of(&fx.node_at("RollABall/CrateA").unwrap(), "Transform").unwrap()
        ["position"]
        .clone();
    assert_near_arr(&crate_a_pos, &[2.0, 0.5, 2.0], 1e-3);

    let crate_b_pos = props_of(&fx.node_at("RollABall/CrateB").unwrap(), "Transform").unwrap()
        ["position"]
        .clone();
    assert!((crate_b_pos[1].as_f64().unwrap() - 0.5).abs() < 1e-3);
    let dx = crate_b_pos[0].as_f64().unwrap() - crate_a_pos[0].as_f64().unwrap();
    let dz = crate_b_pos[2].as_f64().unwrap() - crate_a_pos[2].as_f64().unwrap();
    assert!(dx.hypot(dz) >= 0.99, "CrateB should not overlap CrateA");

    let top_tr = props_of(&fx.node_at("RollABall/TopBox").unwrap(), "Transform").unwrap();
    assert_near_arr(&top_tr["position"], &[2.0, 1.75, 2.0], 1e-3);
    assert!((top_tr["rotation"][1].as_f64().unwrap() + 90.0).abs() < 1.0);
}

struct MockSpatialProvider {
    hit: Option<RaycastHit>,
    bounds: HashMap<u64, NodeWorldBounds>,
    recorded_excludes: Mutex<Vec<Vec<u64>>>,
}

impl SpatialQueryProvider for MockSpatialProvider {
    fn raycast(
        &self,
        origin: Vec3,
        dir: Vec3,
        _max_dist: f32,
        exclude_uids: &[u64],
    ) -> Option<RaycastHit> {
        self.recorded_excludes
            .lock()
            .unwrap()
            .push(exclude_uids.to_vec());
        let h = self.hit?;
        let dist = (h.point - origin).dot(dir.normalize());
        Some(RaycastHit {
            distance: dist.max(0.0),
            ..h
        })
    }

    fn node_bounds(&self, uids: &[u64]) -> Vec<SpatialNodeBounds> {
        uids.iter()
            .filter_map(|&uid| {
                self.bounds
                    .get(&uid)
                    .copied()
                    .map(|bounds| SpatialNodeBounds { uid, bounds })
            })
            .collect()
    }
}

#[test]
fn place_op_uses_mock_spatial_query_provider_for_sloped_surface_and_custom_bounds() {
    let mut fx = RollABallFixture::new();
    // Create a MeshRenderer-only node (no collider) and a support node with custom runtime bounds.
    let created = fx
        .apply(
            json!([
                {
                    "op": "create",
                    "name": "Lamp",
                    "transform": { "position": [4.0, 10.0, 4.0] },
                    "components": [{ "type": "MeshRenderer" }]
                },
                {
                    "op": "create",
                    "name": "Pedestal",
                    "transform": { "position": [8.0, 0.0, 8.0] },
                    "components": [{ "type": "MeshRenderer" }]
                },
                {
                    "op": "create",
                    "name": "Statue",
                    "components": [{ "type": "MeshRenderer" }]
                }
            ]),
            None,
            false,
        )
        .unwrap();
    let lamp_uid = created["created"][0]["uid"].as_u64().unwrap();
    let pedestal_uid = created["created"][1]["uid"].as_u64().unwrap();
    let statue_uid = created["created"][2]["uid"].as_u64().unwrap();

    // Sloped terrain normal tilted 30 degrees toward +X, hitting at (4, 3, 4).
    let slope_normal = Vec3::new(0.5, (3.0_f32).sqrt() * 0.5, 0.0).normalize();
    let mut bounds = HashMap::new();
    // Lamp local bounds [-0.5, 0.0, -0.5]..[0.5, 2.0, 0.5] -> pivot at bottom (bottom_offset = 0)
    bounds.insert(
        lamp_uid,
        NodeWorldBounds::from_model_and_local(
            Mat4::IDENTITY,
            Vec3::new(-0.5, 0.0, -0.5),
            Vec3::new(0.5, 2.0, 0.5),
        ),
    );
    // Pedestal local bounds height 3.0 ([0..3] centered at y=1.5 -> top at y=3.0)
    bounds.insert(
        pedestal_uid,
        NodeWorldBounds::from_model_and_local(
            Mat4::from_translation(Vec3::new(8.0, 0.0, 8.0)),
            Vec3::new(-1.0, 0.0, -1.0),
            Vec3::new(1.0, 3.0, 1.0),
        ),
    );
    // Statue centered around origin [-0.4, -1.0, -0.4]..[0.4, 1.0, 0.4] -> bottom_offset = 1.0
    bounds.insert(
        statue_uid,
        NodeWorldBounds::from_model_and_local(
            Mat4::IDENTITY,
            Vec3::new(-0.4, -1.0, -0.4),
            Vec3::new(0.4, 1.0, 0.4),
        ),
    );

    let mock = MockSpatialProvider {
        hit: Some(RaycastHit {
            point: Vec3::new(4.0, 3.0, 4.0),
            normal: slope_normal,
            distance: 7.0,
            hit_uid: None,
        }),
        bounds,
        recorded_excludes: Mutex::new(Vec::new()),
    };

    let placed = fx
        .call_with_spatial(
            "apply_scene_operations",
            json!({
                "operations": [
                    {
                        "op": "place",
                        "node": { "uid": lamp_uid },
                        "on": "ground",
                        "align_to_surface": true
                    },
                    {
                        "op": "place",
                        "node": { "uid": statue_uid },
                        "on": { "uid": pedestal_uid }
                    }
                ]
            }),
            &mock,
        )
        .unwrap();
    assert_eq!(placed["applied"], 2);

    // Lamp snapped to mock raycast hit (4, 3, 4) and aligned +Y to slope_normal!
    let lamp = fx.node_at("RollABall/Lamp").unwrap();
    assert_near_arr(&lamp["transform"]["position"], &[4.0, 3.0, 4.0], 1e-3);
    let lamp_euler = Vec3::new(
        lamp["transform"]["euler_degrees"][0].as_f64().unwrap() as f32,
        lamp["transform"]["euler_degrees"][1].as_f64().unwrap() as f32,
        lamp["transform"]["euler_degrees"][2].as_f64().unwrap() as f32,
    );
    let aligned_up = euler_degrees_to_quat(lamp_euler) * Vec3::Y;
    assert!((aligned_up - slope_normal).length() < 1e-2);

    // Excluded UIDs included Lamp's own UID.
    let excludes = mock.recorded_excludes.lock().unwrap();
    assert!(!excludes.is_empty());
    assert!(excludes[0].contains(&lamp_uid));

    // Statue placed on top of Pedestal's custom bounds (y = 3.0 + bottom_offset 1.0 = 4.0).
    let statue = fx.node_at("RollABall/Statue").unwrap();
    assert_near_arr(&statue["transform"]["position"], &[8.0, 4.0, 8.0], 1e-3);
}

// ============================================== authoring_assets parity tests ===

#[test]
fn create_or_update_asset_round_trip_dry_run_and_validation() {
    let mut fx = RollABallFixture::new();
    let path = "res://assets/rpc_tool_material.masset";

    // Dry run on new asset previews changes without touching disk.
    let dry = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": path,
                "type": "material", // case-insensitive match
                "fields": { "roughness": 0.25 },
                "dry_run": true
            }),
        )
        .unwrap();
    assert_eq!(dry["dry_run"], true);
    assert_eq!(dry["created"], true);
    assert_eq!(dry["type"], "Material");
    assert_eq!(dry["fields_written"], json!(["roughness"]));
    assert!(!fx.root().join("assets/rpc_tool_material.masset").exists());

    // Create asset
    let created = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": path,
                "type": "Material",
                "fields": { "roughness": 0.25 },
                "create_only": true
            }),
        )
        .unwrap();
    assert_eq!(created["path"], path);
    assert_eq!(created["type"], "Material");
    assert_eq!(created["created"], true);
    assert_eq!(created["fields_written"], json!(["roughness"]));
    assert_eq!(created["stored"]["properties"]["roughness"], 0.25);
    assert!(fx.root().join("assets/rpc_tool_material.masset").exists());
    assert_eq!(fx.scene.selected_asset(), path);

    // Update existing asset (with dry_run diff check first)
    let dry_upd = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": path,
                "fields": { "roughness": 0.75, "unlit": true },
                "dry_run": true
            }),
        )
        .unwrap();
    assert_eq!(dry_upd["created"], false);
    assert_eq!(dry_upd["before"]["roughness"], 0.25);
    assert_eq!(dry_upd["after"]["roughness"], 0.75);

    let updated = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": path,
                "fields": { "roughness": 0.75, "unlit": true }
            }),
        )
        .unwrap();
    assert_eq!(updated["created"], false);
    assert_eq!(updated["type"], "Material");
    assert_eq!(updated["fields_written"], json!(["roughness", "unlit"]));
    assert_eq!(updated["stored"]["properties"]["roughness"], 0.75);
    assert_eq!(updated["stored"]["properties"]["unlit"], true);

    // create_only refuses existing file
    let again = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": path,
                "type": "Material",
                "fields": {},
                "create_only": true
            }),
        )
        .unwrap_err();
    assert!(again.message.contains("already exists"));

    // Type mismatch on existing asset is refused
    let wrong_type = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": path,
                "type": "PhysicsMaterial",
                "fields": {}
            }),
        )
        .unwrap_err();
    assert!(wrong_type.message.contains("has type 'Material'"));

    // Bad field name offers suggestion and does not create file.
    let bad_field = fx
        .call(
            "create_or_update_asset",
            json!({
                "path": "res://assets/never_created.masset",
                "type": "Material",
                "fields": { "roughnes": 0.5 }
            }),
        )
        .unwrap_err();
    assert_eq!(bad_field.suggestion.as_deref(), Some("roughness"));
    assert!(!fx.root().join("assets/never_created.masset").exists());

    // Bad asset paths & missing type
    for bad_path in [
        "res://../outside.masset",
        "assets/x.masset",
        "/tmp/x.masset",
        "res://assets/x.txt",
    ] {
        assert!(
            fx.call(
                "create_or_update_asset",
                json!({ "path": bad_path, "type": "Material", "fields": {} })
            )
            .is_err(),
            "expected failure for {bad_path}"
        );
    }
    let no_type = fx
        .call(
            "create_or_update_asset",
            json!({ "path": "res://assets/no_type.masset", "fields": {} }),
        )
        .unwrap_err();
    assert!(no_type.message.contains("type is required"));
}

// ====================================================== M5 scene RPC tests ===

#[test]
fn wire_event_callback_add_replace_remove_clear_and_validate() {
    let mut fx = RollABallFixture::new();
    fx.schema.register_component(ComponentSchema {
        name: "M5TestTrigger".to_owned(),
        category: "Scripts".to_owned(),
        description: String::new(),
        is_script: true,
        removable: true,
        fields: vec![make_field("entered", FieldType::Event, &Value::Array(vec![]))],
        methods: Vec::new(),
        from_schema: false,
    });
    fx.schema.register_component(ComponentSchema {
        name: "M5TestHealth".to_owned(),
        category: "Scripts".to_owned(),
        description: String::new(),
        is_script: true,
        removable: true,
        fields: Vec::new(),
        methods: vec![MethodSchema {
            name: "TakeDamage".to_owned(),
            signature: "void TakeDamage(float)".to_owned(),
            doc: String::new(),
            languages: vec!["cpp".to_owned()],
        }],
        from_schema: false,
    });

    fx.apply(
        json!([
            { "op": "create", "name": "GoalZone", "components": [{ "type": "M5TestTrigger" }] },
            { "op": "create", "name": "Door", "components": [{ "type": "M5TestHealth" }] }
        ]),
        None,
        false,
    )
    .unwrap();

    // Wire GoalZone.M5TestTrigger.entered -> Door.GameObject.SetActive(false).
    let wired = fx
        .call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "target_node": { "path": "Door" },
                "target_component": "GameObject",
                "method": "SetActive",
                "argument": false
            }),
        )
        .unwrap();
    assert_eq!(wired["callbacks"].as_array().unwrap().len(), 1);
    assert_eq!(wired["callbacks"][0]["component"], "GameObject");
    assert_eq!(wired["callbacks"][0]["method"], "SetActive");
    assert_eq!(wired["callbacks"][0]["argument"], false);

    // Add second callback targeting M5TestHealth.TakeDamage(15.5).
    let wired2 = fx
        .call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "target_node": { "path": "Door" },
                "target_component": "M5TestHealth",
                "method": "TakeDamage",
                "argument": 15.5
            }),
        )
        .unwrap();
    assert_eq!(wired2["callbacks"].as_array().unwrap().len(), 2);

    // Remove the first callback.
    let removed = fx
        .call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "action": "remove",
                "target_node": { "path": "Door" },
                "target_component": "GameObject",
                "method": "SetActive",
                "argument": false
            }),
        )
        .unwrap();
    assert_eq!(removed["callbacks"].as_array().unwrap().len(), 1);
    assert_eq!(removed["callbacks"][0]["method"], "TakeDamage");

    // Replace all callbacks with a single one.
    let replaced = fx
        .call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "action": "replace",
                "target_node": { "path": "Door" },
                "target_component": "GameObject",
                "method": "SetActive",
                "argument": true
            }),
        )
        .unwrap();
    assert_eq!(replaced["callbacks"].as_array().unwrap().len(), 1);
    assert_eq!(replaced["callbacks"][0]["argument"], true);

    // Wrong argument type is rejected.
    assert!(
        fx.call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "target_node": { "path": "Door" },
                "target_component": "GameObject",
                "method": "SetActive",
                "argument": "not-a-bool"
            })
        )
        .is_err()
    );

    // Unknown method is rejected with suggestion.
    let bad_method = fx
        .call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "target_node": { "path": "Door" },
                "target_component": "GameObject",
                "method": "SetActiv",
                "argument": true
            }),
        )
        .unwrap_err();
    assert_eq!(bad_method.suggestion.as_deref(), Some("SetActive"));

    // Clear removes all callbacks and records a tagged undo step.
    let cleared = fx
        .call(
            "wire_event_callback",
            json!({
                "source_node": { "path": "GoalZone" },
                "source_component": "M5TestTrigger",
                "event_field": "entered",
                "action": "clear"
            }),
        )
        .unwrap();
    assert!(cleared["callbacks"].as_array().unwrap().is_empty());
    assert_eq!(fx.scene.undo_stack().last_undo_source(), Some("test-agent"));
}

#[test]
fn create_prefab_from_node_and_from_spec() {
    let mut fx = RollABallFixture::new();
    fx.apply(
        json!([
            {
                "op": "create",
                "id": "crate",
                "name": "Crate",
                "components": [{ "type": "MeshRenderer", "props": { "mesh": "cube" } }]
            },
            {
                "op": "create",
                "parent": { "alias": "crate" },
                "name": "Lid"
            },
            {
                "op": "create",
                "name": "AfterCrate"
            }
        ]),
        None,
        false,
    )
    .unwrap();

    let crate_idx_before = fx
        .scene
        .map()
        .root()
        .children
        .iter()
        .position(|c| c.name == "Crate")
        .unwrap();

    let res = fx
        .call(
            "create_prefab_from_node",
            json!({
                "path": "res://prefabs/crate.mprefab",
                "node": { "path": "Crate" },
                "replace_with_instance": true
            }),
        )
        .unwrap();
    assert_eq!(res["node_count"], 2);
    assert_eq!(res["replaced_in_scene"], true);
    assert_eq!(res["instance_node"]["name"], "Crate");

    // Sibling order preserved in scene!
    let crate_idx_after = fx
        .scene
        .map()
        .root()
        .children
        .iter()
        .position(|c| c.name == "Crate")
        .unwrap();
    assert_eq!(crate_idx_after, crate_idx_before);
    assert_eq!(
        fx.scene.map().find_node("Crate").unwrap().prefab,
        "res://prefabs/crate.mprefab"
    );

    // Saved file starts with [mprefab] and reloads cleanly.
    let abs_prefab = fx.root().join("prefabs/crate.mprefab");
    let text = fs::read_to_string(&abs_prefab).unwrap();
    assert!(text.contains("[mprefab]"));
    let reloaded = Map::load_from_file(&abs_prefab, Some(fx.root())).unwrap();
    assert_eq!(reloaded.node_count(), 2);

    // Refuses overwrite unless overwrite: true
    assert!(
        fx.call(
            "create_prefab_from_node",
            json!({
                "path": "res://prefabs/crate.mprefab",
                "node": { "path": "Crate" },
                "replace_with_instance": false
            })
        )
        .unwrap_err()
        .message
        .contains("already exists")
    );

    // Refuses replacing map root
    assert!(
        fx.call(
            "create_prefab_from_node",
            json!({
                "path": "res://prefabs/root.mprefab",
                "node": { "path": "RollABall" },
                "replace_with_instance": true
            })
        )
        .is_err()
    );

    // 2. Create prefab directly from a declarative spec.
    let spec_res = fx
        .call(
            "create_prefab_from_node",
            json!({
                "path": "res://prefabs/block.mprefab",
                "spec": {
                    "name": "Block",
                    "tag": "Block",
                    "components": [{ "type": "MeshRenderer", "props": { "mesh": "cube" } }],
                    "children": [{ "name": "Highlight" }]
                }
            }),
        )
        .unwrap();
    assert_eq!(spec_res["node_count"], 2);
    assert_eq!(spec_res["replaced_in_scene"], false);

    let reloaded_spec =
        Map::load_from_file(fx.root().join("prefabs/block.mprefab"), Some(fx.root())).unwrap();
    assert_eq!(reloaded_spec.root().name, "Block");
    assert_eq!(reloaded_spec.root().tag, "Block");
    assert_eq!(reloaded_spec.node_count(), 2);
}

#[test]
fn dispatch_scene_tool_lists_all_12_and_rejects_unknown_with_suggestion() {
    assert_eq!(SCENE_TOOL_NAMES.len(), 12);
    for &name in SCENE_TOOL_NAMES {
        assert!(is_scene_tool(name), "{name} should be recognized");
    }
    assert!(!is_scene_tool("not_a_scene_tool"));

    let mut fx = RollABallFixture::new();
    let err = fx.call("find_node", json!({})).unwrap_err();
    assert!(err.is_unknown_tool());
    assert_eq!(err.suggestion.as_deref(), Some("find_nodes"));
    assert_eq!(err.to_json()["suggestion"], "find_nodes");
}
