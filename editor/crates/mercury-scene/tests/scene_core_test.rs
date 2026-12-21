// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};

use glam::{Quat, Vec2, Vec3, Vec4};
use mercury_fbs as fbs;
use mercury_mtext::{Color, Value};
use mercury_scene::inspector::{
    PropertyContext, PropertyError, build_asset_inspector, build_asset_inspector_json,
    build_available_components, build_data_asset_inspector, build_inspector_json,
    build_node_inspector, coerce_field_value, set_asset_property_coerced,
    set_component_properties_coerced, set_component_property_coerced, set_component_raw_value,
};
use mercury_scene::map::{
    ComponentData, DataAsset, EditorScene, Map, MapNode, NodePreset, NodeQuery, NodeSelector,
    euler_degrees_to_quat, sanitize_node_name,
};
use mercury_scene::undo::{HUMAN_SOURCE, UndoStack};
use mercury_schema::{FieldSchema, FieldType, SchemaRegistry};
use serde_json::json;
use tempfile::TempDir;

fn repo_root() -> PathBuf {
    // CARGO_MANIFEST_DIR = <repo>/editor_gpui/crates/mercury-scene
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(Path::parent)
        .and_then(Path::parent)
        .expect("repo root")
        .to_path_buf()
}

fn collect_files_with_ext(dir: &Path, ext: &str, out: &mut Vec<PathBuf>) {
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        let p = entry.path();
        if p.is_dir() {
            collect_files_with_ext(&p, ext, out);
        } else if p.extension().and_then(|e| e.to_str()) == Some(ext) {
            out.push(p);
        }
    }
}

fn sample_schema_registry() -> SchemaRegistry {
    let engine_json = r#"{
        "components": [
            {
                "name": "Transform",
                "category": "Core",
                "description": "Position, rotation and scale",
                "is_script": false,
                "removable": false,
                "fields": [
                    { "name": "position", "type": "Vector3", "default": [0.0, 0.0, 0.0], "tooltip": "Local position" },
                    { "name": "rotation", "type": "Vector3", "default": [0.0, 0.0, 0.0], "tooltip": "Euler degrees" },
                    { "name": "scale", "type": "Vector3", "default": [1.0, 1.0, 1.0], "tooltip": "Local scale" }
                ]
            },
            {
                "name": "SpriteRenderer",
                "category": "Rendering",
                "description": "Renders a 2D sprite",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "Material", "tooltip": "Sprite material" },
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
                    { "name": "mass", "type": "float", "default": 1.0 },
                    { "name": "motion_type", "type": "enum", "default": "dynamic", "enum_values": ["static", "kinematic", "dynamic"] },
                    { "name": "allow_sleeping", "type": "bool", "default": true }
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
            }
        ],
        "asset_types": [
            {
                "name": "Material",
                "description": "Surface material",
                "fields": [
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0], "tooltip": "Base albedo tint" },
                    { "name": "metallic", "type": "float", "default": 0.0 },
                    { "name": "smoothness", "type": "float", "default": 0.5 },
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

    let mut reg = SchemaRegistry::from_json_str(engine_json).expect("valid engine schema");
    let mschema = r#"[mschema]
format = 2

[[script]]
name = "EnemyAI"
description = "Chases a target node"

[[field]]
name = "target"
script = "EnemyAI"
[field.props]
default = { path = "" }
tooltip = "Target node to follow"

[[field]]
name = "speed"
script = "EnemyAI"
[field.props]
default = 5.0

[[field]]
name = "mode"
script = "EnemyAI"
[field.props]
default = "patrol"
enum = ["idle", "patrol", "chase"]

[[field]]
name = "waypoints"
script = "EnemyAI"
[field.props]
default = []
element = "Vector3"

[[field]]
name = "on_spotted"
script = "EnemyAI"
[field.props]
default = []
event = true

[[asset]]
name = "EnemyConfig"
description = "Custom enemy stats"
[asset.props]
max_hp = 100
aggro_radius = 12.5
"#;
    reg.merge_scripts_mschema_str(mschema)
        .expect("merge scripts.mschema");
    reg
}

// ------------------------------------------------------------------ 1. Real Examples Round-Trip ---

#[test]
fn every_example_mmap_round_trips_byte_for_byte() {
    let examples_dir = repo_root().join("examples");
    let mut maps = Vec::new();
    collect_files_with_ext(&examples_dir, "mmap", &mut maps);
    maps.sort();
    assert!(maps.len() >= 6, "expected >= 6 example maps, found {}", maps.len());

    for path in maps {
        let original = fs::read_to_string(&path).expect("read example .mmap");
        let map = Map::load_from_str(&original)
            .unwrap_or_else(|e| panic!("failed to load {}: {e}", path.display()));
        let saved = map.save_to_string();
        assert_eq!(
            saved,
            original,
            "byte-for-byte mismatch for {}",
            path.display()
        );
    }
}

#[test]
fn every_example_masset_round_trips_byte_for_byte_and_cooks_to_fbs() {
    let examples_dir = repo_root().join("examples");
    let mut assets = Vec::new();
    collect_files_with_ext(&examples_dir, "masset", &mut assets);
    assets.sort();
    assert!(!assets.is_empty(), "expected example .masset files");

    for path in assets {
        let original = fs::read_to_string(&path).expect("read example .masset");
        let res_path = format!(
            "res://{}",
            path.strip_prefix(&examples_dir)
                .unwrap()
                .to_string_lossy()
                .replace('\\', "/")
        );
        let asset = DataAsset::load_from_str(&original, &res_path)
            .unwrap_or_else(|e| panic!("failed to load {}: {e}", path.display()));
        assert_eq!(
            asset.save_to_string(),
            original,
            "byte-for-byte mismatch for {}",
            path.display()
        );

        let cooked = asset.cook_to_fbs();
        assert!(fbs::cooked_asset_buffer_has_identifier(&cooked));
        let root = fbs::root_as_cooked_asset(&cooked).expect("valid CookedAsset");
        assert_eq!(root.type_name(), Some(asset.asset_type.as_str()));
        let reloaded = DataAsset::load_cooked(&cooked).expect("reload CookedAsset");
        assert_eq!(reloaded, asset);
    }
}

#[test]
fn pong_map_structure_and_ext_resource_resolution() {
    let pong_map = repo_root().join("examples/pong/Content/Maps/main.mmap");
    let map = Map::load_from_file(&pong_map, None).expect("load pong main.mmap");
    assert_eq!(map.root().name, "Pong");

    let ball = map.find_node("Ball").expect("Ball node");
    let sprite = ball.find_component("SpriteRenderer").expect("SpriteRenderer");
    assert_eq!(
        sprite.properties.get("material"),
        Some(&Value::ResourceRef(
            "res://Content/Assets/white.masset".to_owned()
        ))
    );

    let left = map.find_node("Walls/Left").expect("Walls/Left");
    assert_eq!(map.path_of(left.uid).as_deref(), Some("Walls/Left"));
    assert_eq!(map.full_path_of(left.uid).as_deref(), Some("Pong/Walls/Left"));
    let walls = map.find_node("Walls").expect("Walls");
    assert_eq!(map.parent_uid_of(left.uid), Some(walls.uid));

    let exts = map.ext_resources();
    assert_eq!(exts.len(), 4);
    assert_eq!(exts[0].id, "1");
    assert_eq!(exts[0].resource_type, "UXML");
    assert_eq!(exts[1].path, "res://Content/Assets/white.masset");
    assert_eq!(exts[1].resource_type, "Material");
}

// ------------------------------------------------------------------ 2. Malformed Files & Limits ---

#[test]
fn rejects_broken_maps_and_excessive_depth() {
    assert!(Map::load_from_str("[[node]]\nname = \"A\"\n").is_err());

    let bad_parent = Map::load_from_str(
        "[mmap]\nformat = 2\n\n[[node]]\nname = \"A\"\n\n[[node]]\nname = \"B\"\nparent = \"X\"\n",
    )
    .unwrap_err()
    .to_string();
    assert!(bad_parent.contains("parent"), "got: {bad_parent}");

    let missing_ext = Map::load_from_str(
        "[mmap]\nformat = 2\n\n[[node]]\nname = \"A\"\n\n[[component]]\nnode = \".\"\ntype = \"T\"\n[component.props]\nm = { ext = \"9\" }\n",
    )
    .unwrap_err()
    .to_string();
    assert!(missing_ext.contains("not declared"), "got: {missing_ext}");

    let future_fmt = Map::load_from_str("[mmap]\nformat = 99\n\n[[node]]\nname = \"A\"\n")
        .unwrap_err()
        .to_string();
    assert!(future_fmt.contains("newer"), "got: {future_fmt}");

    // Deep hierarchy > 128 rejected.
    let mut deep = String::from("[mmap]\nformat = 2\n\n[[node]]\nname = \"Root\"\n");
    let mut parent = String::from(".");
    for i in 0..140 {
        let name = format!("n{i}");
        deep.push_str(&format!(
            "\n[[node]]\nname = \"{name}\"\nparent = \"{parent}\"\n"
        ));
        parent = if parent == "." {
            name
        } else {
            format!("{parent}/{name}")
        };
    }
    let err = Map::load_from_str(&deep).unwrap_err().to_string();
    assert!(err.contains("deep"), "got: {err}");
}

// ------------------------------------------------------------------ 3. Tree Mutations & NodePaths ---

#[test]
fn editing_keeps_sibling_names_unique_and_rewrites_node_paths() {
    assert_eq!(sanitize_node_name("A/B\"C\\D\n"), "ABCD");
    assert_eq!(sanitize_node_name("."), "Node");
    assert_eq!(sanitize_node_name(".."), "Node");
    assert_eq!(sanitize_node_name(""), "Node");

    let mut map = Map::new();
    let root_uid = map.root().uid;

    let walls = map.add_node(Some(root_uid), "Walls", None).unwrap();
    let left = map.add_node(Some(walls), "Left", None).unwrap();
    let left2 = map.add_node(Some(walls), "Left", None).unwrap();
    let left3 = map.add_node(Some(walls), "Left2", None).unwrap();
    assert_eq!(map.find_by_uid(left2).unwrap().name, "Left2");
    assert_eq!(map.find_by_uid(left3).unwrap().name, "Left3");

    let game = map.add_node(Some(root_uid), "Game", None).unwrap();
    let mut goal = ComponentData::new("Goal");
    goal.properties
        .set("wall", Value::NodePath("Walls/Left".to_owned()));
    goal.properties
        .set("group", Value::NodePath("Walls".to_owned()));
    goal.properties.set(
        "targets",
        Value::Array(vec![Value::NodePath("Walls/Left".to_owned())]),
    );
    map.find_by_uid_mut(game).unwrap().components.push(goal);

    // Rename rewrites NodePaths everywhere, including inside arrays.
    let actual = map.rename_node(walls, "Edges").unwrap();
    assert_eq!(actual, "Edges");
    let g_comp = &map.find_by_uid(game).unwrap().components[0];
    assert_eq!(
        g_comp.properties.get("wall"),
        Some(&Value::NodePath("Edges/Left".to_owned()))
    );
    assert_eq!(
        g_comp.properties.get("group"),
        Some(&Value::NodePath("Edges".to_owned()))
    );
    assert_eq!(
        g_comp.properties.get("targets"),
        Some(&Value::Array(vec![Value::NodePath(
            "Edges/Left".to_owned()
        )]))
    );

    // Reparent updates NodePaths and refuses cycles.
    assert!(map.reparent_node(left, root_uid, None));
    assert_eq!(map.path_of(left).as_deref(), Some("Left"));
    assert_eq!(
        map.find_by_uid(game).unwrap().components[0]
            .properties
            .get("wall"),
        Some(&Value::NodePath("Left".to_owned()))
    );
    assert!(!map.reparent_node(walls, walls, None));
    assert!(!map.reparent_node(root_uid, walls, None));

    // Duplicate assigns fresh UIDs, inserts right after original, and rewrites internal self-refs.
    let sub = map.add_node(Some(game), "Sub", None).unwrap();
    map.find_by_uid_mut(game).unwrap().components[0]
        .properties
        .set("sub_ref", Value::NodePath("Game/Sub".to_owned()));
    let copy = map.duplicate_node(game).unwrap();
    assert_ne!(copy, game);
    assert_eq!(map.find_by_uid(copy).unwrap().name, "Game2");
    assert_eq!(
        map.find_by_uid(copy).unwrap().components[0]
            .properties
            .get("sub_ref"),
        Some(&Value::NodePath("Game2/Sub".to_owned()))
    );
    let copy_sub = map.find_node("Game2/Sub").unwrap();
    assert_ne!(copy_sub.uid, sub);

    // Remove works on non-root, fails on root.
    assert!(map.remove_node(walls));
    assert!(map.find_node("Edges").is_none());
    assert!(!map.remove_node(root_uid));

    // Save + reload fixed point.
    let saved = map.save_to_string();
    let reloaded = Map::load_from_str(&saved).expect("reload edited map");
    assert_eq!(reloaded.save_to_string(), saved);
    assert_eq!(reloaded.node_count(), map.node_count());
}

// ------------------------------------------------------------------ 4. Prefabs: Override-Only Save, Rebase & Extract ---

#[test]
fn prefab_override_only_save_rebase_and_extract_subtree() {
    // Build a Turret prefab with internal NodePath references.
    let mut turret_prefab = Map::from_root(MapNode::new("Turret"));
    let t_root = turret_prefab.root().uid;
    turret_prefab.root_mut().tag = "Enemy".to_owned();
    let mut tf = ComponentData::new("Transform");
    tf.properties.set("position", Vec3::new(0.0, 1.0, 0.0));
    turret_prefab.root_mut().components.push(tf);
    let mut ai = ComponentData::new("TurretAI");
    ai.properties
        .set("barrel", Value::NodePath("Barrel".to_owned()));
    ai.properties.set("self_ref", Value::NodePath(".".to_owned()));
    ai.properties.set("fire_rate", 2.0_f64);
    turret_prefab.root_mut().components.push(ai);
    turret_prefab
        .root_mut()
        .components
        .push(ComponentData::new("BoxCollider"));

    let barrel = turret_prefab.add_node(Some(t_root), "Barrel", None).unwrap();
    let mut b_tf = ComponentData::new("Transform");
    b_tf.properties.set("position", Vec3::new(0.0, 0.5, 1.0));
    turret_prefab
        .find_by_uid_mut(barrel)
        .unwrap()
        .components
        .push(b_tf);

    let prefab_text = turret_prefab.save_prefab_to_string();
    assert!(prefab_text.starts_with("[mprefab]\nformat = 2"));

    // Instantiate prefab in a level map under "Arena".
    let mut level = Map::from_root(MapNode::new("Level"));
    let root_uid = level.root().uid;
    let arena = level.add_node(Some(root_uid), "Arena", None).unwrap();
    let inst = level
        .add_prefab_instance(
            Some(arena),
            "TurretA",
            "res://prefabs/turret.mprefab",
            &turret_prefab,
        )
        .unwrap();

    // NodePaths inside the instance were rebased to Arena/TurretA.
    let inst_node = level.find_by_uid(inst).unwrap();
    assert_eq!(inst_node.prefab, "res://prefabs/turret.mprefab");
    assert!(!inst_node.from_prefab);
    assert!(inst_node.has_prefab_base());
    let inst_ai = inst_node.find_component("TurretAI").unwrap();
    assert_eq!(
        inst_ai.properties.get("barrel"),
        Some(&Value::NodePath("Arena/TurretA/Barrel".to_owned()))
    );
    assert_eq!(
        inst_ai.properties.get("self_ref"),
        Some(&Value::NodePath("Arena/TurretA".to_owned()))
    );

    let inst_barrel = level.find_node("Arena/TurretA/Barrel").unwrap();
    assert!(inst_barrel.from_prefab);
    assert_eq!(level.prefab_instance_root_uid(inst_barrel.uid), Some(inst));

    // Unmodified prefab instance saves ZERO component or prefab-child sections!
    let clean_save = level.save_to_string();
    assert!(clean_save.contains("instance = { ext = \"1\" }"));
    assert!(!clean_save.contains("[[component]]"), "unexpected components in unmodified prefab save:\n{clean_save}");
    assert!(!clean_save.contains("name = \"Barrel\""), "unexpected child node in unmodified prefab save:\n{clean_save}");

    // Apply overrides:
    // 1. Override one property on TurretAI (fire_rate = 5.0), leave others unchanged.
    level
        .find_by_uid_mut(inst)
        .unwrap()
        .find_component_mut("TurretAI")
        .unwrap()
        .properties
        .set("fire_rate", 5.0_f64);
    // 2. Remove BoxCollider from instance.
    let box_idx = level
        .find_by_uid(inst)
        .unwrap()
        .components
        .iter()
        .position(|c| c.type_name == "BoxCollider")
        .unwrap();
    level.find_by_uid_mut(inst).unwrap().components.remove(box_idx);
    // 3. Add a new PointLight component.
    let mut light = ComponentData::new("PointLight");
    light.properties.set("intensity", 3.5_f64);
    level.find_by_uid_mut(inst).unwrap().components.push(light);
    // 4. Override tag & active on prefab child Barrel.
    let b_uid = level.find_node("Arena/TurretA/Barrel").unwrap().uid;
    level.find_by_uid_mut(b_uid).unwrap().tag = "HotBarrel".to_owned();
    level.find_by_uid_mut(b_uid).unwrap().active = false;

    let overridden_save = level.save_to_string();
    assert!(overridden_save.contains("fire_rate = 5.0"));
    assert!(!overridden_save.contains("self_ref"), "unchanged prefab prop must not be written");
    assert!(overridden_save.contains("removed = true"));
    assert!(overridden_save.contains("type = \"PointLight\""));
    assert!(overridden_save.contains("tag = \"HotBarrel\""));
    assert!(overridden_save.contains("active = false"));

    // Reload with prefab loader and verify exact reconstructed state + fixed-point save.
    let mut prefab_store: HashMap<String, Map> = HashMap::new();
    prefab_store.insert("res://prefabs/turret.mprefab".to_owned(), turret_prefab.clone());
    let mut loader = |p: &str| prefab_store.get(p).cloned();
    let reloaded =
        Map::load_from_str_with_prefabs(&overridden_save, Some(&mut loader)).expect("reload with prefab");

    let r_inst = reloaded.find_node("Arena/TurretA").unwrap();
    assert_eq!(
        r_inst
            .find_component("TurretAI")
            .unwrap()
            .properties
            .get("fire_rate"),
        Some(&Value::Float(5.0))
    );
    assert_eq!(
        r_inst
            .find_component("TurretAI")
            .unwrap()
            .properties
            .get("barrel"),
        Some(&Value::NodePath("Arena/TurretA/Barrel".to_owned()))
    );
    assert!(r_inst.find_component("BoxCollider").is_none());
    assert!(r_inst.find_component("PointLight").is_some());
    let r_barrel = reloaded.find_node("Arena/TurretA/Barrel").unwrap();
    assert_eq!(r_barrel.tag, "HotBarrel");
    assert!(!r_barrel.active);
    assert_eq!(reloaded.save_to_string(), overridden_save);

    // Extract subtree as a standalone prefab: strips prefab metadata & un-rebases NodePaths!
    let extracted = reloaded
        .extract_subtree_as_prefab(r_inst.uid)
        .expect("extract subtree");
    assert!(!extracted.root().from_prefab);
    assert!(extracted.root().prefab.is_empty());
    assert!(extracted.root().prefab_base.is_empty());
    assert_eq!(
        extracted
            .root()
            .find_component("TurretAI")
            .unwrap()
            .properties
            .get("barrel"),
        Some(&Value::NodePath("Barrel".to_owned()))
    );
    assert_eq!(
        extracted
            .root()
            .find_component("TurretAI")
            .unwrap()
            .properties
            .get("self_ref"),
        Some(&Value::NodePath(".".to_owned()))
    );
    let extracted_barrel = extracted.find_node("Barrel").unwrap();
    assert!(!extracted_barrel.from_prefab);

    // Disk round-trip with project_root prefab expansion.
    let tmp = TempDir::new().unwrap();
    fs::create_dir_all(tmp.path().join("prefabs")).unwrap();
    fs::create_dir_all(tmp.path().join("maps")).unwrap();
    turret_prefab
        .save_prefab(tmp.path().join("prefabs/turret.mprefab"))
        .unwrap();
    reloaded.save(tmp.path().join("maps/level.mmap")).unwrap();

    let from_disk =
        Map::load_from_file(tmp.path().join("maps/level.mmap"), Some(tmp.path())).unwrap();
    assert_eq!(from_disk.save_to_string(), overridden_save);
}

#[test]
fn prefab_nesting_cycle_is_rejected() {
    let cyclic = "[mprefab]\nformat = 2\n\n[[ext_resource]]\nid = \"1\"\npath = \"res://loop.mprefab\"\ntype = \"Prefab\"\n\n[[node]]\nname = \"Loop\"\n\n[[node]]\nname = \"Child\"\nparent = \".\"\ninstance = { ext = \"1\" }\n";
    let tmp = TempDir::new().unwrap();
    fs::write(tmp.path().join("loop.mprefab"), cyclic).unwrap();
    let err = Map::load_from_file(tmp.path().join("loop.mprefab"), Some(tmp.path()));
    assert!(err.is_err(), "recursive prefab cycle must fail");
}

// ------------------------------------------------------------------ 5. In-Memory FlatBuffers Cooking ---

#[test]
fn cook_to_fbs_produces_valid_cooked_map_and_round_trips() {
    let mut map = Map::from_root(MapNode::new("CookTest"));
    let root_uid = map.root().uid;
    let hero = map.add_node(Some(root_uid), "Hero", None).unwrap();
    map.find_by_uid_mut(hero).unwrap().tag = "Player".to_owned();
    map.find_by_uid_mut(hero).unwrap().layer = 4;

    let mut comp = ComponentData::new("KitchenSink");
    comp.properties.set("flag", true);
    comp.properties.set("count", 42_i64);
    comp.properties.set("speed", 3.5_f64);
    comp.properties.set("label", "Hero");
    comp.properties.set("uv", Vec2::new(0.25, 0.75));
    comp.properties.set("pos", Vec3::new(1.0, 2.0, 3.0));
    comp.properties.set("v4", Vec4::new(1.0, 2.0, 3.0, 4.0));
    comp.properties
        .set("rot_q", Quat::from_xyzw(0.0, 0.0, 0.0, 1.0));
    comp.properties
        .set("tint", Color::new(0.2, 0.4, 0.6, 1.0));
    comp.properties
        .set("target", Value::NodePath("Hero/Weapon".to_owned()));
    comp.properties.set(
        "mat",
        Value::ResourceRef("res://assets/hero.masset".to_owned()),
    );
    comp.properties.set(
        "scores",
        Value::Array(vec![Value::Int(10), Value::String("gold".to_owned())]),
    );
    map.find_by_uid_mut(hero).unwrap().components.push(comp);
    let weapon = map.add_node(Some(hero), "Weapon", None).unwrap();
    map.set_resource_type("res://assets/hero.masset", "Material");

    let buf = map.cook_to_fbs(None);
    assert!(fbs::cooked_map_buffer_has_identifier(&buf));

    let cooked = fbs::root_as_cooked_map(&buf).expect("valid CookedMap");
    assert_eq!(cooked.format_version(), 2);
    assert!(!cooked.is_prefab());
    let nodes = cooked.nodes().unwrap();
    assert_eq!(nodes.len(), 3);
    assert_eq!(nodes.get(0).parent_idx(), -1);
    assert_eq!(nodes.get(0).name(), Some("CookTest"));
    assert_eq!(nodes.get(1).parent_idx(), 0);
    assert_eq!(nodes.get(1).uid(), hero);
    assert_eq!(nodes.get(1).tag(), Some("Player"));
    assert_eq!(nodes.get(1).layer(), 4);
    assert_eq!(nodes.get(2).parent_idx(), 1);
    assert_eq!(nodes.get(2).uid(), weapon);

    let c0 = nodes.get(1).components().unwrap().get(0);
    assert_eq!(c0.type_name(), Some("KitchenSink"));
    assert_eq!(c0.type_hash(), fbs::fnv1a_64(b"KitchenSink"));

    let exts = cooked.ext_resources().unwrap();
    assert_eq!(exts.len(), 1);
    assert_eq!(exts.get(0).type_name(), Some("Material"));
    assert_eq!(
        exts.get(0).resource().unwrap().path_hash(),
        fbs::fnv1a_64(b"res://assets/hero.masset")
    );

    // Reload from cooked buffer and verify fidelity.
    let reloaded = Map::load_cooked(&buf).expect("load_cooked");
    assert_eq!(reloaded.node_count(), 3);
    assert_eq!(reloaded.find_by_uid(hero).unwrap().tag, "Player");
    let r_comp = reloaded
        .find_by_uid(hero)
        .unwrap()
        .find_component("KitchenSink")
        .unwrap();
    assert_eq!(r_comp.properties.get("count"), Some(&Value::Int(42)));
    assert_eq!(
        r_comp.properties.get("pos"),
        Some(&Value::Vec3(Vec3::new(1.0, 2.0, 3.0)))
    );
    assert_eq!(
        r_comp.properties.get("mat"),
        Some(&Value::ResourceRef("res://assets/hero.masset".to_owned()))
    );
    assert_eq!(
        r_comp.properties.get("scores"),
        Some(&Value::Array(vec![
            Value::Int(10),
            Value::String("gold".to_owned())
        ]))
    );

    // Also cook real Pong map directly in memory.
    let pong = Map::load_from_file(repo_root().join("examples/pong/Content/Maps/main.mmap"), None)
        .unwrap();
    let pong_buf = pong.cook_to_fbs(None);
    let pong_cooked = fbs::root_as_cooked_map(&pong_buf).expect("valid Pong CookedMap");
    assert_eq!(pong_cooked.nodes().unwrap().len(), pong.node_count());
}

// ------------------------------------------------------------------ 6. Undo / Redo, Coalescing & Agent Session Revert ---

#[test]
fn undo_redo_coalescing_and_per_client_session_revert() {
    let mut state = 0i32;
    let mut stack = UndoStack::with_max_steps(state, 50);

    assert!(!stack.can_undo());
    assert!(!stack.can_redo());

    // 1. Keyed coalescing: 5 drag ticks under key "pos_drag" collapse into 1 undo step.
    stack.begin_edit(Some("pos_drag"));
    for tick in 1..=5 {
        state = tick * 10;
        stack.record_change_at(&state, "Move node", true, 1000 + tick as u64);
    }
    stack.commit_edit(&state);
    assert_eq!(stack.undo_depth(), 1);
    assert_eq!(state, 50);

    // Switching coalescing key without explicit commit splits cleanly into a second step.
    stack.begin_edit(Some("rot_drag"));
    state = 60;
    stack.record_change_at(&state, "Rotate node", true, 2000);
    stack.begin_edit(Some("scale_drag"));
    state = 70;
    stack.record_change_at(&state, "Scale node", true, 2100);
    stack.commit_edit(&state);
    assert_eq!(stack.undo_depth(), 3);

    // Undo / redo round-trip.
    assert!(stack.undo(&mut state).is_some());
    assert_eq!(state, 60);
    assert!(stack.undo(&mut state).is_some());
    assert_eq!(state, 50);
    assert!(stack.undo(&mut state).is_some());
    assert_eq!(state, 0);
    assert!(stack.undo(&mut state).is_none());

    assert!(stack.redo(&mut state).is_some());
    assert_eq!(state, 50);
    assert!(stack.redo(&mut state).is_some());
    assert_eq!(state, 60);

    // New edit clears redo stack.
    stack.with_source("agent-alpha", |s| {
        state = 100;
        s.record_change_at(&state, "Agent op 1", false, 3000);
        state = 200;
        s.record_change_at(&state, "Agent op 2", false, 3001);
    });
    assert!(!stack.can_redo());
    assert_eq!(stack.last_undo_source(), Some("agent-alpha"));

    // Human edit after agent edits causes revert_client_session to refuse.
    state = 250;
    stack.record_change_at(&state, "Human tweak", false, 3100);
    assert_eq!(stack.last_undo_source(), Some(HUMAN_SOURCE));

    let refused = stack.revert_client_session(&mut state, None);
    assert!(!refused.ok);
    assert!(
        refused
            .error
            .as_deref()
            .unwrap_or("")
            .contains("human edit"),
        "expected human edit refusal, got {:?}",
        refused.error
    );
    assert_eq!(state, 250);

    // Undo the human edit -> revert_client_session now reverts both agent-alpha steps!
    stack.undo(&mut state);
    assert_eq!(state, 200);

    let reverted = stack.revert_client_session(&mut state, None);
    assert!(reverted.ok, "revert failed: {:?}", reverted.error);
    assert_eq!(reverted.steps_reverted, 2);
    assert_eq!(reverted.client, "agent-alpha");
    assert_eq!(state, 60);

    // History snapshot reflects metadata cleanly.
    let snap = stack.history_snapshot();
    assert_eq!(snap.undo_depth, 2);
    assert_eq!(snap.redo_depth, 3);
    assert!(snap.can_undo);
    assert!(snap.can_redo);
    assert_eq!(snap.undo_entries[0].description, "Move node");
    assert_eq!(snap.undo_entries[0].source, HUMAN_SOURCE);
    assert!(stack.history_snapshot_json().is_object());

    // Human edit between two agent-alpha sessions refuses revert too.
    stack.with_source("agent-alpha", |s| {
        state = 300;
        s.record_change_at(&state, "Session 1", false, 4000);
    });
    state = 310;
    stack.record_change_at(&state, "Human middle", false, 4100);
    stack.with_source("agent-alpha", |s| {
        state = 320;
        s.record_change_at(&state, "Session 2", false, 4200);
    });
    let between_err = stack.revert_client_session(&mut state, Some("agent-alpha"));
    assert!(!between_err.ok);
    assert!(
        between_err
            .error
            .as_deref()
            .unwrap_or("")
            .contains("between agent edits")
    );
}

#[test]
fn editor_scene_presets_hierarchy_queries_and_undo_session() {
    let schema = sample_schema_registry();
    let mut scene = EditorScene::new();
    let root_uid = scene.map().root().uid;

    // Create presets (two cameras -> second gets current = false).
    let cam1 = scene.create_preset(Some(root_uid), NodePreset::Camera).unwrap();
    let cam2 = scene.create_preset(Some(root_uid), NodePreset::Camera).unwrap();
    assert_eq!(
        scene
            .map()
            .find_by_uid(cam2)
            .unwrap()
            .find_component("Camera")
            .unwrap()
            .properties
            .get("current"),
        Some(&Value::Bool(false))
    );

    let cube = scene
        .with_edit_source("mcp-agent", |s| {
            let c = s.create_preset(Some(root_uid), NodePreset::Cube).unwrap();
            s.set_node_tag(c, "Interactable");
            s.set_node_transform(
                c,
                Vec3::new(1.0, 2.0, 3.0),
                Vec3::new(0.0, 90.0, 0.0),
                Vec3::ONE,
                false,
            );
            c
        });

    assert!(scene.is_dirty());
    assert_eq!(scene.selected_uid(), cube);

    // Hierarchy JSON matches expected flat pre-order structure.
    let hier = scene.to_hierarchy();
    assert_eq!(hier.len(), 4);
    assert_eq!(hier[0].uid, root_uid);
    assert_eq!(hier[0].parent_uid, 0);
    assert_eq!(hier[0].depth, 0);
    assert_eq!(hier[0].path, ".");
    assert!(hier[0].has_children);
    assert_eq!(hier[1].uid, cam1);
    assert_eq!(hier[1].parent_uid, root_uid);
    assert_eq!(hier[1].depth, 1);
    assert!(scene.to_hierarchy_json().is_array());

    // find_nodes with glob, component, tag, and did-you-mean on bad component.
    let cams = scene
        .find_nodes(
            &NodeQuery {
                name_glob: Some("cam*".to_owned()),
                component: Some("Camera".to_owned()),
                ..Default::default()
            },
            Some(&schema),
        )
        .unwrap();
    assert_eq!(cams.nodes.len(), 2);
    assert!(!cams.truncated);

    let bad_comp = scene
        .find_nodes(
            &NodeQuery {
                component: Some("Camra".to_owned()),
                ..Default::default()
            },
            Some(&schema),
        )
        .unwrap_err();
    assert_eq!(bad_comp.suggestion.as_deref(), Some("Camera"));

    // get_node by uid, string uid, full path, relative path, and "."
    let sel_str_uid = NodeSelector::from_json(&json!({"uid": cube.to_string()})).unwrap();
    let cube_json = scene.get_node(&sel_str_uid, true, true).unwrap();
    assert_eq!(cube_json["name"], "Cube");
    assert_eq!(cube_json["path"], "Root/Cube");
    assert_eq!(cube_json["node_path"], "Cube");
    assert_eq!(cube_json["transform"]["position"], json!([1.0, 2.0, 3.0]));
    let expected_q = euler_degrees_to_quat(Vec3::new(0.0, 90.0, 0.0));
    let actual_q = cube_json["transform"]["rotation"].as_array().unwrap();
    assert!((actual_q[1].as_f64().unwrap() as f32 - expected_q.y).abs() < 1e-5);
    assert!((actual_q[3].as_f64().unwrap() as f32 - expected_q.w).abs() < 1e-5);

    let sel_path = NodeSelector::from_json(&json!({"path": "Root/Cube"})).unwrap();
    assert_eq!(
        scene.resolve_node(&sel_path).unwrap().uid,
        cube
    );
    let miss = scene
        .resolve_node(&NodeSelector::Path("Root/Cub".to_owned()))
        .unwrap_err();
    assert_eq!(miss.suggestion.as_deref(), Some("Root/Cube"));

    // Revert agent session removes all 3 mcp-agent steps (create cube + tag + transform).
    let rev = scene.revert_client_session(Some("mcp-agent"));
    assert!(rev.ok);
    assert_eq!(rev.steps_reverted, 3);
    assert!(scene.map().find_by_uid(cube).is_none());
}

// ------------------------------------------------------------------ 7. Schema-Driven Inspector & Property Coercion ---

#[test]
fn schema_driven_inspector_snapshot_prefab_diffs_and_coercion() {
    let schema = sample_schema_registry();
    let tmp = TempDir::new().unwrap();
    fs::create_dir_all(tmp.path().join("assets")).unwrap();
    let white_mat = DataAsset::load_from_file(
        repo_root().join("examples/pong/Content/Assets/white.masset"),
        "res://assets/white.masset",
    )
    .unwrap();
    white_mat.save(tmp.path().join("assets/white.masset")).unwrap();

    // Build a prefab and instantiate it in EditorScene.
    let mut prefab = Map::from_root(MapNode::new("Unit"));
    prefab.root_mut().components.push(ComponentData::new("Transform"));
    let mut rb = ComponentData::new("Rigidbody");
    rb.properties.set("mass", 2.0_f64);
    prefab.root_mut().components.push(rb);
    prefab.root_mut().components.push(ComponentData::new("SpriteRenderer"));

    let mut scene = EditorScene::new();
    scene.set_project_root(Some(tmp.path().to_path_buf()));
    let root_uid = scene.map().root().uid;
    let inst_uid = scene
        .map_mut()
        .add_prefab_instance(Some(root_uid), "Unit1", "res://prefabs/unit.mprefab", &prefab)
        .unwrap();
    scene.select(Some(inst_uid));

    // Attach merged script component EnemyAI and remove SpriteRenderer.
    assert!(scene.add_component(inst_uid, "EnemyAI"));
    let sprite_idx = scene
        .map()
        .find_by_uid(inst_uid)
        .unwrap()
        .components
        .iter()
        .position(|c| c.type_name == "SpriteRenderer")
        .unwrap();
    assert!(scene.remove_component(inst_uid, sprite_idx));

    // Coerced property mutations via PropertyContext.
    let ctx = PropertyContext::with_project_root(&schema, tmp.path());
    let rb_idx = scene
        .map()
        .find_by_uid(inst_uid)
        .unwrap()
        .components
        .iter()
        .position(|c| c.type_name == "Rigidbody")
        .unwrap();

    // Int promoted to float, valid enum accepted.
    let res = set_component_property_coerced(
        &mut scene,
        inst_uid,
        rb_idx,
        "mass",
        &json!(5),
        ctx,
        false,
    )
    .unwrap();
    assert_eq!(res.value, Value::Float(5.0));
    assert_eq!(res.rpc_json, json!(5.0));
    assert!(res.inspector_info.overridden);
    assert!(res.inspector_info.prefab_overridden);

    // Invalid enum rejected with suggestion.
    let bad_enum = set_component_property_coerced(
        &mut scene,
        inst_uid,
        rb_idx,
        "motion_type",
        &json!("kinemtic"),
        ctx,
        false,
    )
    .unwrap_err();
    assert_eq!(bad_enum.suggestion(), Some("kinematic"));

    // Unknown field rejected with suggestion.
    let bad_field = set_component_property_coerced(
        &mut scene,
        inst_uid,
        rb_idx,
        "mas",
        &json!(2.0),
        ctx,
        false,
    )
    .unwrap_err();
    assert_eq!(bad_field.suggestion(), Some("mass"));

    // Batch set on merged script component EnemyAI (including NodePath, enum, Vector3 list, event).
    let ai_idx = scene
        .map()
        .find_by_uid(inst_uid)
        .unwrap()
        .components
        .iter()
        .position(|c| c.type_name == "EnemyAI")
        .unwrap();
    let batch = set_component_properties_coerced(
        &mut scene,
        inst_uid,
        ai_idx,
        &[
            ("target".to_owned(), json!({"path": "."})),
            ("mode".to_owned(), json!("chase")),
            ("waypoints".to_owned(), json!([[1, 2, 3], {"vec3": [4, 5, 6]}])),
            (
                "on_spotted".to_owned(),
                json!([[{"path": "."}, "EnemyAI", "Alert", 1]]),
            ),
        ],
        ctx,
        false,
    )
    .unwrap();
    assert_eq!(batch.len(), 4);
    assert_eq!(batch[0].value, Value::NodePath(".".to_owned()));
    assert_eq!(batch[1].value, Value::String("chase".to_owned()));

    // Atomic batch rollback: if 2nd prop fails, 1st prop is NOT written.
    let before_speed = scene
        .map()
        .find_by_uid(inst_uid)
        .unwrap()
        .components[ai_idx]
        .properties
        .get("speed")
        .cloned();
    assert!(
        set_component_properties_coerced(
            &mut scene,
            inst_uid,
            ai_idx,
            &[
                ("speed".to_owned(), json!(99.0)),
                ("mode".to_owned(), json!("invalid_mode")),
            ],
            ctx,
            false,
        )
        .is_err()
    );
    assert_eq!(
        scene
            .map()
            .find_by_uid(inst_uid)
            .unwrap()
            .components[ai_idx]
            .properties
            .get("speed")
            .cloned(),
        before_speed
    );

    // Override node tag & build inspector snapshot.
    scene.set_node_tag(inst_uid, "Boss");
    let insp = build_node_inspector(&scene, inst_uid, &schema).unwrap();
    assert_eq!(insp.name, "Unit1");
    assert_eq!(insp.tag, "Boss");
    assert!(insp.tag_overridden);
    assert!(!insp.layer_overridden);
    assert!(insp.has_transform);
    assert_eq!(insp.removed_prefab_components, vec!["SpriteRenderer"]);

    // Transform is non-removable, Rigidbody has range on mass & enum_values on motion_type,
    // EnemyAI is marked prefab_added.
    let tf_info = insp.components.iter().find(|c| c.comp_type == "Transform").unwrap();
    assert!(!tf_info.removable);
    assert_eq!(tf_info.groups[0].name, "Transform");

    let rb_info = insp.components.iter().find(|c| c.comp_type == "Rigidbody").unwrap();
    assert!(rb_info.removable);
    let mass_prop = rb_info.properties.iter().find(|p| p.name == "mass").unwrap();
    assert_eq!(mass_prop.value, json!(5.0));
    assert!(mass_prop.overridden);
    assert!(mass_prop.prefab_overridden);
    assert_eq!(mass_prop.range.unwrap().min, Some(0.0));
    let mt_prop = rb_info.properties.iter().find(|p| p.name == "motion_type").unwrap();
    assert_eq!(mt_prop.kind, "enum");
    assert_eq!(mt_prop.enum_values, vec!["static", "kinematic", "dynamic"]);

    let ai_info = insp.components.iter().find(|c| c.comp_type == "EnemyAI").unwrap();
    assert!(ai_info.prefab_added);

    // Available components excludes Transform, Rigidbody, EnemyAI, includes Camera & SpriteRenderer.
    let avail = build_available_components(scene.selected_node(), &schema);
    let avail_names: Vec<&str> = avail.iter().map(|c| c.name.as_str()).collect();
    assert!(avail_names.contains(&"Camera"));
    assert!(avail_names.contains(&"SpriteRenderer"));
    assert!(!avail_names.contains(&"Transform"));
    assert!(!avail_names.contains(&"EnemyAI"));

    // Inspector JSON serializes cleanly.
    let insp_json = build_inspector_json(&scene, &schema);
    assert_eq!(insp_json["uid"], inst_uid);
    assert_eq!(insp_json["has_transform"], true);

    // Raw mtext value setting works.
    let raw_res = set_component_raw_value(
        &mut scene,
        inst_uid,
        ai_idx,
        "speed",
        "12.5",
        &schema,
        false,
    )
    .unwrap();
    assert_eq!(raw_res.value, Value::Float(12.5));

    // Asset inspector on real .masset file + coercion + path traversal security.
    let asset_insp = build_asset_inspector(tmp.path(), "res://assets/white.masset", &schema)
        .expect("inspect white.masset");
    assert_eq!(asset_insp.kind, "material");
    assert_eq!(asset_insp.asset_type, "Material");
    assert!(asset_insp.has_preview);
    assert!(asset_insp.preview_is_3d);
    let col_prop = asset_insp
        .properties
        .iter()
        .find(|p| p.name == "color")
        .unwrap();
    assert_eq!(col_prop.kind, "color");
    assert!(col_prop.overridden);
    assert_eq!(col_prop.tooltip, "Base albedo tint");
    let metal_prop = asset_insp
        .properties
        .iter()
        .find(|p| p.name == "metallic")
        .unwrap();
    assert!(!metal_prop.overridden);
    assert_eq!(metal_prop.range.unwrap().max, Some(1.0));

    // Path traversal is refused.
    assert!(build_asset_inspector(tmp.path(), "res://../etc/passwd", &schema).is_none());
    assert!(build_asset_inspector_json(tmp.path(), "res://missing.masset", &schema).is_null());

    // Mutate DataAsset with schema coercion & inspect in-memory.
    let mut editable_mat = white_mat.clone();
    let set_metal = set_asset_property_coerced(
        &mut editable_mat,
        "metallic",
        None,
        &json!(0.8),
        &schema,
        Some(tmp.path()),
    )
    .unwrap();
    assert_eq!(set_metal.value, Value::Float(0.8));

    // Resource validation checks file existence when project_root is provided.
    let missing_tex = set_asset_property_coerced(
        &mut editable_mat,
        "texture",
        None,
        &json!({"res": "res://assets/does_not_exist.png"}),
        &schema,
        Some(tmp.path()),
    );
    assert!(matches!(missing_tex, Err(PropertyError::InvalidValue { .. })));

    // Existing resource passes.
    fs::write(tmp.path().join("assets/albedo.png"), b"png").unwrap();
    let ok_tex = set_asset_property_coerced(
        &mut editable_mat,
        "texture",
        None,
        &json!("res://assets/albedo.png"),
        &schema,
        Some(tmp.path()),
    )
    .unwrap();
    assert_eq!(
        ok_tex.value,
        Value::ResourceRef("res://assets/albedo.png".to_owned())
    );
    let mem_insp = build_data_asset_inspector(&editable_mat, &schema);
    assert_eq!(mem_insp.asset_type, "Material");
    assert_eq!(
        mem_insp
            .properties
            .iter()
            .find(|p| p.name == "texture")
            .unwrap()
            .value,
        json!("res://assets/albedo.png")
    );

    // Direct coerce_field_value checks: fractional int rejected, 3-component color rejected.
    let int_field = FieldSchema {
        name: "count".to_owned(),
        field_type: FieldType::Int,
        default: json!(0),
        enum_values: vec![],
        asset_type: String::new(),
        tooltip: String::new(),
        element: String::new(),
        runtime_writable: false,
        script_field_writable: false,
    };
    assert_eq!(coerce_field_value(&int_field, &json!(3.0), None).unwrap(), Value::Int(3));
    assert!(coerce_field_value(&int_field, &json!(3.5), None).is_err());

    let color_field = FieldSchema {
        name: "tint".to_owned(),
        field_type: FieldType::Color,
        default: json!([1, 1, 1, 1]),
        enum_values: vec![],
        asset_type: String::new(),
        tooltip: String::new(),
        element: String::new(),
        runtime_writable: false,
        script_field_writable: false,
    };
    assert!(coerce_field_value(&color_field, &json!([1.0, 0.0, 0.0]), None).is_err());
    assert_eq!(
        coerce_field_value(&color_field, &json!({"color": [1.0, 0.5, 0.25, 1.0]}), None).unwrap(),
        Value::Color(Color::new(1.0, 0.5, 0.25, 1.0))
    );
}

#[test]
fn extract_subtree_preserves_nested_prefab_and_multi_component_overrides_roundtrip() {
    // Inner prefab.
    let mut inner = Map::from_root(MapNode::new("Inner"));
    let mut c1 = ComponentData::new("TagSlot");
    c1.properties.set("label", "first");
    let mut c2 = ComponentData::new("TagSlot");
    c2.properties.set("label", "second");
    inner.root_mut().components.push(c1);
    inner.root_mut().components.push(c2);

    // Outer map containing a container node with a nested prefab instance inside it.
    let mut world = Map::from_root(MapNode::new("World"));
    let root_uid = world.root().uid;
    let group = world.add_node(Some(root_uid), "Group", None).unwrap();
    let nested = world
        .add_prefab_instance(Some(group), "InnerInst", "res://inner.mprefab", &inner)
        .unwrap();

    // Override only the 2nd TagSlot component (index = 1) on the nested prefab instance.
    world
        .find_by_uid_mut(nested)
        .unwrap()
        .find_component_nth_mut("TagSlot", 1)
        .unwrap()
        .properties
        .set("label", "second_override");

    let saved = world.save_to_string();
    assert!(saved.contains("index = 1"));
    assert!(saved.contains("label = \"second_override\""));
    assert!(!saved.contains("label = \"first\""));

    let mut store = HashMap::new();
    store.insert("res://inner.mprefab".to_owned(), inner.clone());
    let mut loader = |p: &str| store.get(p).cloned();
    let reloaded = Map::load_from_str_with_prefabs(&saved, Some(&mut loader)).unwrap();
    let r_nested = reloaded.find_node("Group/InnerInst").unwrap();
    assert_eq!(
        r_nested
            .find_component_nth("TagSlot", 0)
            .unwrap()
            .properties
            .get("label"),
        Some(&Value::String("first".to_owned()))
    );
    assert_eq!(
        r_nested
            .find_component_nth("TagSlot", 1)
            .unwrap()
            .properties
            .get("label"),
        Some(&Value::String("second_override".to_owned()))
    );

    // Extracting Group as a prefab preserves the nested InnerInst prefab link.
    let group_uid = reloaded.find_node("Group").unwrap().uid;
    let extracted = reloaded.extract_subtree_as_prefab(group_uid).unwrap();
    let ex_nested = extracted.find_node("InnerInst").unwrap();
    assert_eq!(ex_nested.prefab, "res://inner.mprefab");
}

#[test]
fn reparent_same_parent_index_adjustment_and_disk_scene_workflow() {
    let mut map = Map::new();
    let root_uid = map.root().uid;
    let a = map.add_node(Some(root_uid), "A", None).unwrap();
    let _b = map.add_node(Some(root_uid), "B", None).unwrap();
    let _c = map.add_node(Some(root_uid), "C", None).unwrap();

    // Moving index 0 ("A") to target index 2 shifts downward -> order becomes B, A, C.
    assert!(map.reparent_node(a, root_uid, Some(2)));
    let names: Vec<&str> = map.root().children.iter().map(|n| n.name.as_str()).collect();
    assert_eq!(names, vec!["B", "A", "C"]);

    // Disk EditorScene workflow: save_map_as -> edit -> save_map -> open_map -> cook_to_fbs.
    let tmp = TempDir::new().unwrap();
    fs::create_dir_all(tmp.path().join("maps")).unwrap();
    let mut scene = EditorScene::with_map(map, "");
    scene.save_map_as(tmp.path(), "res://maps/test.mmap").unwrap();
    assert!(!scene.is_dirty());

    let new_uid = scene.create_node(None, "D").unwrap();
    assert!(scene.is_dirty());
    scene.save_map(tmp.path()).unwrap();
    assert!(!scene.is_dirty());

    let prefab = scene
        .save_subtree_as_prefab(tmp.path(), new_uid, "res://maps/d.mprefab")
        .unwrap();
    assert_eq!(prefab.root().name, "D");

    let mut reopened = EditorScene::new();
    reopened.open_map(tmp.path(), "res://maps/test.mmap").unwrap();
    assert_eq!(reopened.map().node_count(), 5);
    let cooked = reopened.cook_to_fbs(None);
    assert!(fbs::cooked_map_buffer_has_identifier(&cooked));
    assert_eq!(
        fbs::root_as_cooked_map(&cooked)
            .unwrap()
            .nodes()
            .unwrap()
            .len(),
        5
    );
}

#[test]
fn material_and_sprite_renderer_texture_filter_schema_and_inspector() {
    let schema_json = r#"{
        "components": [
            {
                "name": "SpriteRenderer",
                "category": "Rendering",
                "description": "Draws a 2D sprite",
                "is_script": false,
                "removable": true,
                "fields": [
                    { "name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "Material" },
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0], "runtime_writable": true },
                    { "name": "texture_filter", "type": "enum", "default": "inherit", "enum_values": ["inherit", "linear", "nearest"], "runtime_writable": true }
                ]
            }
        ],
        "asset_types": [
            {
                "name": "Material",
                "description": "Surface material",
                "fields": [
                    { "name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0] },
                    { "name": "texture", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture" },
                    { "name": "texture_filter", "type": "enum", "default": "linear", "enum_values": ["linear", "nearest"] }
                ]
            }
        ]
    }"#;
    let schema = SchemaRegistry::from_json_str(schema_json).expect("valid schema");

    // 1. Material asset inspector exposes texture_filter as enum with default "linear" in Appearance group.
    let mut mat_asset = DataAsset::new("Material", "res://Assets/pixel.masset");
    let insp = build_data_asset_inspector(&mat_asset, &schema);
    let mat_filter = insp
        .properties
        .iter()
        .find(|p| p.name == "texture_filter")
        .expect("Material texture_filter property");
    assert_eq!(mat_filter.kind, "enum");
    assert_eq!(mat_filter.value, json!("linear"));
    assert_eq!(mat_filter.enum_values, vec!["linear", "nearest"]);
    assert_eq!(mat_filter.group.as_deref(), Some("Appearance"));

    // Coerce Material.texture_filter to "nearest" and reject invalid enum value.
    let coerced = set_asset_property_coerced(
        &mut mat_asset,
        "texture_filter",
        Some("enum"),
        &json!("nearest"),
        &schema,
        None,
    )
    .expect("set nearest on Material");
    assert_eq!(coerced.value, Value::String("nearest".to_owned()));
    assert!(
        set_asset_property_coerced(
            &mut mat_asset,
            "texture_filter",
            Some("enum"),
            &json!("neares"),
            &schema,
            None,
        )
        .is_err()
    );

    // 2. SpriteRenderer inspector exposes texture_filter override with default "inherit" in Appearance group.
    let mut scene = EditorScene::new();
    let sprite_uid = scene.create_node(None, "PixelHero").unwrap();
    assert!(scene.add_component(sprite_uid, "SpriteRenderer"));
    let comp_idx = scene
        .map()
        .find_by_uid(sprite_uid)
        .unwrap()
        .components
        .iter()
        .position(|c| c.type_name == "SpriteRenderer")
        .expect("SpriteRenderer index");
    scene.select(Some(sprite_uid));

    let node_insp =
        build_node_inspector(&scene, sprite_uid, &schema).expect("inspector for PixelHero");
    let sr = node_insp
        .components
        .iter()
        .find(|c| c.comp_type == "SpriteRenderer")
        .expect("SpriteRenderer component");
    let sr_filter = sr
        .properties
        .iter()
        .find(|p| p.name == "texture_filter")
        .expect("SpriteRenderer texture_filter property");
    assert_eq!(sr_filter.kind, "enum");
    assert_eq!(sr_filter.value, json!("inherit"));
    assert_eq!(sr_filter.enum_values, vec!["inherit", "linear", "nearest"]);
    assert_eq!(sr_filter.group.as_deref(), Some("Appearance"));

    // Coerce SpriteRenderer.texture_filter to "nearest" and verify serialization round-trip.
    let sr_coerced = set_component_property_coerced(
        &mut scene,
        sprite_uid,
        comp_idx,
        "texture_filter",
        &json!("nearest"),
        PropertyContext::new(&schema),
        false,
    )
    .expect("set nearest on SpriteRenderer");
    assert_eq!(sr_coerced.value, Value::String("nearest".to_owned()));

    let updated = build_node_inspector(&scene, sprite_uid, &schema).expect("updated inspector");
    let updated_sr = updated
        .components
        .iter()
        .find(|c| c.comp_type == "SpriteRenderer")
        .unwrap();
    let updated_filter = updated_sr
        .properties
        .iter()
        .find(|p| p.name == "texture_filter")
        .unwrap();
    assert_eq!(updated_filter.value, json!("nearest"));
    assert!(updated_filter.overridden);
}
