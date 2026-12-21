// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::fs;
use std::path::{Path, PathBuf};

use mercury_mtext::{Color, Value, Vec3};
use mercury_schema::{
    ComponentSchema, FieldType, SchemaRegistry, Severity, ValidationReport, suggest,
    validate_project,
};

fn repo_root() -> PathBuf {
    // CARGO_MANIFEST_DIR = <repo>/editor_gpui/crates/mercury-schema
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .nth(3)
        .expect("repo root")
        .to_path_buf()
}

/// Realistic built-in engine schema JSON matching `Mercury::introspection::EngineSchemaJson()`
/// for all built-in components and asset types used across `examples/*`.
fn sample_engine_schema_json() -> &'static str {
    r#"{
  "runtime_writable_note": "runtime_writable means the field can be set through the generic script field API.",
  "components": [
    {
      "name": "Transform",
      "category": "Core",
      "description": "Position, rotation and scale of the node",
      "is_script": false,
      "removable": false,
      "fields": [
        {"name": "position", "type": "Vector3", "default": [0.0, 0.0, 0.0], "enum_values": [], "asset_type": "", "tooltip": "", "element": "", "runtime_writable": true, "script_field_writable": true},
        {"name": "rotation", "type": "Vector3", "default": [0.0, 0.0, 0.0], "enum_values": [], "asset_type": "", "tooltip": "", "element": "", "runtime_writable": true, "script_field_writable": true},
        {"name": "scale", "type": "Vector3", "default": [1.0, 1.0, 1.0], "enum_values": [], "asset_type": "", "tooltip": "", "element": "", "runtime_writable": true, "script_field_writable": true}
      ],
      "methods": []
    },
    {
      "name": "Camera",
      "category": "Rendering",
      "description": "Renders the game",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "fov", "type": "float", "default": 60.0},
        {"name": "fit_height", "type": "float", "default": 0.0},
        {"name": "near_clip", "type": "float", "default": 0.1},
        {"name": "far_clip", "type": "float", "default": 1000.0},
        {"name": "background", "type": "Color", "default": [0.1, 0.1, 0.1, 1.0]},
        {"name": "skybox", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture"},
        {"name": "skybox_intensity", "type": "float", "default": 30000.0},
        {"name": "current", "type": "bool", "default": true},
        {"name": "enabled", "type": "bool", "default": true},
        {"name": "culling_mask", "type": "int", "default": -1},
        {"name": "depth", "type": "float", "default": 0.0},
        {"name": "clear", "type": "enum", "default": "color", "enum_values": ["skybox", "color", "depth_only", "nothing"]},
        {"name": "overlay", "type": "bool", "default": false},
        {"name": "base_camera", "type": "NodePath", "default": {"path": ""}},
        {"name": "target_texture", "type": "Resource", "default": {"res": ""}, "asset_type": "RenderTexture"},
        {"name": "post_processing", "type": "bool", "default": true}
      ],
      "methods": []
    },
    {
      "name": "DirectionalLight",
      "category": "Rendering",
      "description": "Sunlight along -Z",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0]},
        {"name": "intensity", "type": "float", "default": 1.0},
        {"name": "ambient", "type": "Color", "default": [0.2, 0.2, 0.2, 1.0]},
        {"name": "ground_ambient", "type": "Color", "default": [0.0, 0.0, 0.0, 0.0]},
        {"name": "cast_shadows", "type": "bool", "default": true},
        {"name": "shadow_bias", "type": "float", "default": 0.005},
        {"name": "shadow_normal_bias", "type": "float", "default": 0.02},
        {"name": "shadow_distance", "type": "float", "default": 50.0},
        {"name": "angular_radius", "type": "float", "default": 0.5}
      ],
      "methods": []
    },
    {
      "name": "MeshRenderer",
      "category": "Rendering",
      "description": "Draws a 3D shape or model",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "mesh", "type": "enum", "default": "cube", "enum_values": ["cube", "sphere", "capsule", "cylinder", "plane", "quad", "model"]},
        {"name": "model", "type": "Resource", "default": {"res": ""}, "asset_type": "Model"},
        {"name": "node", "type": "string", "default": ""},
        {"name": "mesh_scale", "type": "Vector3", "default": [1.0, 1.0, 1.0]},
        {"name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0], "runtime_writable": true},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "Material"},
        {"name": "materials", "type": "list", "default": [], "element": "Resource", "asset_type": "Material"},
        {"name": "visible", "type": "bool", "default": true, "runtime_writable": true},
        {"name": "cast_shadows", "type": "bool", "default": true},
        {"name": "rendering_layers", "type": "int", "default": 1}
      ],
      "methods": [
        {"name": "SetModel", "signature": "void SetModel(string res_path)", "doc": "Swaps the model", "languages": ["cpp"]}
      ]
    },
    {
      "name": "SpriteRenderer",
      "category": "Rendering",
      "description": "Draws a colored or textured quad",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0], "runtime_writable": true},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "Material"},
        {"name": "visible", "type": "bool", "default": true, "runtime_writable": true},
        {"name": "sorting_order", "type": "int", "default": 0, "runtime_writable": true}
      ],
      "methods": []
    },
    {
      "name": "Rigidbody",
      "category": "Physics",
      "description": "Lets the node's collider move under physics",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "motion_type", "type": "enum", "default": "dynamic", "enum_values": ["static", "kinematic", "dynamic"]},
        {"name": "mass", "type": "float", "default": 1.0},
        {"name": "motion_quality", "type": "enum", "default": "discrete", "enum_values": ["discrete", "linear_cast"]},
        {"name": "lock_translation_x", "type": "bool", "default": false},
        {"name": "lock_translation_y", "type": "bool", "default": false},
        {"name": "lock_translation_z", "type": "bool", "default": false},
        {"name": "lock_rotation_x", "type": "bool", "default": false},
        {"name": "lock_rotation_y", "type": "bool", "default": false},
        {"name": "lock_rotation_z", "type": "bool", "default": false},
        {"name": "gravity_factor", "type": "float", "default": 1.0},
        {"name": "use_gravity", "type": "bool", "default": true},
        {"name": "linear_damping", "type": "float", "default": 0.05},
        {"name": "angular_damping", "type": "float", "default": 0.05},
        {"name": "allow_sleeping", "type": "bool", "default": true},
        {"name": "allowed_dofs", "type": "enum", "default": "all", "enum_values": ["all", "translation_xyz", "translation_xy", "plane_2d", "translation_x", "translation_y"]}
      ],
      "methods": []
    },
    {
      "name": "BoxCollider",
      "category": "Physics",
      "description": "Box shape for collisions",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "size", "type": "Vector3", "default": [1.0, 1.0, 1.0]},
        {"name": "center", "type": "Vector3", "default": [0.0, 0.0, 0.0]},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial"},
        {"name": "is_trigger", "type": "bool", "default": false}
      ],
      "methods": []
    },
    {
      "name": "SphereCollider",
      "category": "Physics",
      "description": "Sphere shape for collisions",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "radius", "type": "float", "default": 0.5},
        {"name": "center", "type": "Vector3", "default": [0.0, 0.0, 0.0]},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial"},
        {"name": "is_trigger", "type": "bool", "default": false}
      ],
      "methods": []
    },
    {
      "name": "CapsuleCollider",
      "category": "Physics",
      "description": "Capsule shape for collisions",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "radius", "type": "float", "default": 0.5},
        {"name": "height", "type": "float", "default": 2.0},
        {"name": "center", "type": "Vector3", "default": [0.0, 0.0, 0.0]},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial"},
        {"name": "is_trigger", "type": "bool", "default": false}
      ],
      "methods": []
    },
    {
      "name": "CylinderCollider",
      "category": "Physics",
      "description": "Cylinder shape for collisions",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "radius", "type": "float", "default": 0.5},
        {"name": "height", "type": "float", "default": 2.0},
        {"name": "center", "type": "Vector3", "default": [0.0, 0.0, 0.0]},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial"},
        {"name": "is_trigger", "type": "bool", "default": false}
      ],
      "methods": []
    },
    {
      "name": "PlaneCollider",
      "category": "Physics",
      "description": "Infinite static plane for walls",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "normal", "type": "Vector3", "default": [0.0, 1.0, 0.0]},
        {"name": "material", "type": "Resource", "default": {"res": ""}, "asset_type": "PhysicsMaterial"},
        {"name": "is_trigger", "type": "bool", "default": false}
      ],
      "methods": []
    },
    {
      "name": "UIDocument",
      "category": "UI Toolkit",
      "description": "Shows a .uxml document on screen",
      "is_script": false,
      "removable": true,
      "fields": [
        {"name": "source_asset", "type": "Resource", "default": {"res": ""}, "asset_type": "UXML"},
        {"name": "panel_settings", "type": "Resource", "default": {"res": ""}, "asset_type": "PanelSettings"},
        {"name": "sort_order", "type": "float", "default": 0.0}
      ],
      "methods": []
    }
  ],
  "asset_types": [
    {
      "name": "Material",
      "description": "Color and texture for a SpriteRenderer or MeshRenderer",
      "fields": [
        {"name": "color", "type": "Color", "default": [1.0, 1.0, 1.0, 1.0]},
        {"name": "texture", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture"},
        {"name": "tiling", "type": "Vector2", "default": [1.0, 1.0]},
        {"name": "roughness", "type": "float", "default": 0.5},
        {"name": "metallic", "type": "float", "default": 0.0},
        {"name": "offset", "type": "Vector2", "default": [0.0, 0.0]},
        {"name": "emission", "type": "Color", "default": [0.0, 0.0, 0.0, 1.0]},
        {"name": "emission_map", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture"},
        {"name": "normal_map", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture"},
        {"name": "normal_scale", "type": "float", "default": 1.0},
        {"name": "orm_map", "type": "Resource", "default": {"res": ""}, "asset_type": "Texture"},
        {"name": "ao_strength", "type": "float", "default": 1.0},
        {"name": "surface", "type": "enum", "default": "opaque", "enum_values": ["opaque", "transparent", "transmissive"]}
      ]
    },
    {
      "name": "PhysicsMaterial",
      "description": "Friction and bounciness for a collider",
      "fields": [
        {"name": "friction", "type": "float", "default": 0.5},
        {"name": "restitution", "type": "float", "default": 0.0}
      ]
    },
    {
      "name": "PanelSettings",
      "description": "How UI documents scale to the screen",
      "fields": [
        {"name": "scale_mode", "type": "enum", "default": "ConstantPixelSize", "enum_values": ["ConstantPixelSize", "ConstantPhysicalSize", "ScaleWithScreenSize"]},
        {"name": "scale", "type": "float", "default": 1.0},
        {"name": "reference_resolution", "type": "Vector2", "default": [1200.0, 800.0]},
        {"name": "screen_match_mode", "type": "enum", "default": "MatchWidthOrHeight", "enum_values": ["MatchWidthOrHeight", "Shrink", "Expand"]},
        {"name": "match", "type": "float", "default": 0.0},
        {"name": "reference_dpi", "type": "float", "default": 96.0},
        {"name": "theme_style_sheet", "type": "Resource", "default": {"res": ""}, "asset_type": "StyleSheet"},
        {"name": "sort_order", "type": "float", "default": 0.0}
      ]
    }
  ]
}"#
}

fn write_file(path: &Path, content: &str) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).expect("create_dir_all");
    }
    fs::write(path, content).expect("write file");
}

fn has_diagnostic(report: &ValidationReport, needle: &str) -> bool {
    report
        .diagnostics
        .iter()
        .any(|d| d.message.contains(needle) || d.suggestion.contains(needle))
}

#[test]
fn suggest_matches_cpp_behavior() {
    let comps = ["Transform", "Rigidbody", "BoxCollider", "SpriteRenderer"];
    assert_eq!(suggest("Rigidbdy", &comps, 3).first().map(String::as_str), Some("Rigidbody"));

    let fields = ["mass", "speed", "friction", "restitution"];
    assert_eq!(suggest("masss", &fields, 3).first().map(String::as_str), Some("mass"));

    assert_eq!(suggest("RIGIDBODY", &["Rigidbody"], 3), vec!["Rigidbody"]);
    assert_eq!(suggest("hsot", &["shot"], 3), vec!["shot"]);

    assert!(suggest("totallydifferent", &["Rigidbody", "Transform"], 3).is_empty());
    assert!(suggest("x", &["speed"], 3).is_empty());
    assert!(suggest("", &["speed"], 3).is_empty());

    let limited = suggest("mas", &["mass", "masss", "mastic", "maxed", "unrelated"], 2);
    assert!(limited.len() <= 2);
}

#[test]
fn registry_parses_engine_schema_json() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("parse json");
    let rb = reg.find_component("Rigidbody").expect("Rigidbody");
    assert_eq!(rb.category, "Physics");
    assert!(!rb.is_script);
    let mass = rb.find_field("mass").expect("mass");
    assert_eq!(mass.field_type, FieldType::Float);
    assert_eq!(mass.default_as_mtext(), Value::Float(1.0));
    let mt = rb.find_field("motion_type").expect("motion_type");
    assert_eq!(mt.field_type, FieldType::Enum);
    assert_eq!(mt.enum_values, vec!["static", "kinematic", "dynamic"]);

    let tr = reg.find_component("Transform").expect("Transform");
    assert!(!tr.removable);
    let scale = tr.find_field("scale").expect("scale");
    assert_eq!(scale.default_as_mtext(), Value::Vec3(Vec3::ONE));

    let mat = reg.find_asset_type("Material").expect("Material");
    let color = mat.find_field("color").expect("color");
    assert_eq!(color.default_as_mtext(), Value::Color(Color::WHITE));

    // Round-trip through to_json -> from_json_str.
    let json_out = reg.to_json().expect("to_json");
    let reparsed = SchemaRegistry::from_json_str(&json_out).expect("reparse json");
    assert_eq!(reparsed.find_component("Rigidbody"), reg.find_component("Rigidbody"));
}

#[test]
fn registry_merges_scripts_mschema() {
    let mut reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("parse json");
    let mschema = r#"[mschema]
format = 2

[[script]]
name = "Goal"

[[script]]
name = "Rigidbody"

[[field]]
script = "Goal"
name = "speed"
[field.props]
default = 60.0
tooltip = "World units per second"

[[field]]
script = "Goal"
name = "scorer"
[field.props]
default = { nil = true }
enum = ["player", "enemy"]
tooltip = "Who gets the point"

[[field]]
script = "Goal"
name = "waypoints"
[field.props]
default = []
element = "NodePath"

[[field]]
script = "Goal"
name = "on_scored"
[field.props]
default = []
event = true

[[method]]
script = "Goal"
name = "Reset"
arg = ""

[[asset]]
name = "WeaponStats"
description = "Custom game data asset"
[asset.props]
damage = 25
fire_rate = 1.5
"#;
    reg.merge_scripts_mschema_str(mschema).expect("merge mschema");

    // Built-in Rigidbody must not be overwritten by scripts.mschema.
    let rb = reg.find_component("Rigidbody").expect("Rigidbody");
    assert!(!rb.is_script);
    assert!(!rb.from_schema);

    let goal = reg.find_component("Goal").expect("Goal");
    assert!(goal.is_script);
    assert!(goal.from_schema);
    assert_eq!(goal.fields.len(), 4);
    assert_eq!(goal.fields[0].name, "speed");
    assert_eq!(goal.fields[0].field_type, FieldType::Float);
    assert_eq!(goal.fields[0].tooltip, "World units per second");
    assert_eq!(goal.fields[1].name, "scorer");
    assert_eq!(goal.fields[1].field_type, FieldType::Enum);
    assert_eq!(goal.fields[1].enum_values, vec!["player", "enemy"]);
    assert_eq!(goal.fields[2].field_type, FieldType::List);
    assert_eq!(goal.fields[2].element_type(), Some(FieldType::NodePath));
    assert_eq!(goal.fields[3].field_type, FieldType::Event);
    assert_eq!(goal.methods.len(), 1);
    assert_eq!(goal.methods[0].signature, "void Reset()");

    let weapon = reg.find_asset_type("WeaponStats").expect("WeaponStats");
    assert!(weapon.from_schema);
    assert_eq!(weapon.find_field("damage").unwrap().field_type, FieldType::Int);
    assert_eq!(weapon.find_field("fire_rate").unwrap().field_type, FieldType::Float);

    // Clearing schema scripts drops custom schema entries while keeping built-ins.
    reg.clear_schema_scripts();
    assert!(reg.find_component("Goal").is_none());
    assert!(reg.find_asset_type("WeaponStats").is_none());
    assert!(reg.find_component("Rigidbody").is_some());
    assert!(reg.find_asset_type("Material").is_some());
}

#[cfg(unix)]
#[test]
fn runtime_host_loader_uses_versioned_disk_cache() {
    use std::os::unix::fs::PermissionsExt;

    let tmp = tempfile::tempdir().expect("tempdir");
    let cache_dir = tmp.path().join("cache");
    let mock_host = tmp.path().join("mock_runtime_host.sh");
    let schema_file = tmp.path().join("schema.json");
    fs::write(&schema_file, sample_engine_schema_json()).expect("write schema fixture");

    let script = format!(
        "#!/bin/sh\nif [ \"$1\" = \"--dump-engine-schema\" ]; then\n  cat \"{}\"\n  exit 0\nfi\nexit 2\n",
        schema_file.display()
    );
    fs::write(&mock_host, script).expect("write mock host");
    let mut perms = fs::metadata(&mock_host).unwrap().permissions();
    perms.set_mode(0o755);
    fs::set_permissions(&mock_host, perms).unwrap();

    // First call invokes mock runtime host and populates cache.
    let reg1 = SchemaRegistry::load_from_runtime_host_with_cache_dir(
        &mock_host,
        "1.0.0-test",
        &cache_dir,
    )
    .expect("first load");
    assert!(reg1.find_component("Rigidbody").is_some());

    // Remove the binary; second call for the same engine_version must succeed from cache!
    fs::remove_file(&mock_host).expect("remove mock host");
    let reg2 = SchemaRegistry::load_from_runtime_host_with_cache_dir(
        &mock_host,
        "1.0.0-test",
        &cache_dir,
    )
    .expect("cached load");
    assert_eq!(reg1, reg2);

    // A different engine_version misses cache and fails because the binary was removed.
    let err = SchemaRegistry::load_from_runtime_host_with_cache_dir(
        &mock_host,
        "1.0.1-other",
        &cache_dir,
    )
    .unwrap_err();
    assert!(err.to_string().contains("failed to invoke runtime host"));
}

#[test]
fn validate_project_reports_typos_types_and_missing_res() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join("test.mproj"),
        r#"[project]
format = 2
[project.props]
name = "Test"
main_map = "res://maps/main.mmap"
"#,
    );
    write_file(&root.join("assets/tex.png"), "not really a png");
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[ext_resource]]
id = "1"
path = "res://assets/tex.png"
type = "Texture"

[[component]]
node = "."
type = "Transform"

[[component]]
node = "."
type = "Rigidbdy"

[[component]]
node = "."
type = "Rigidbody"
[component.props]
masss = 2.0
motion_type = "kinemtaic"
use_gravity = "nope"

[[component]]
node = "."
type = "MeshRenderer"
[component.props]
material = { ext = "1" }
model = { res = "res://assets/missing.png" }

[[node]]
name = "Root"
"#,
    );

    let report = validate_project(root, &reg);
    assert!(report.has_errors(), "{}", report.to_text());
    assert!(has_diagnostic(&report, "Rigidbody"), "{}", report.to_text());
    assert!(has_diagnostic(&report, "mass"), "{}", report.to_text());
    assert!(has_diagnostic(&report, "kinematic"), "{}", report.to_text());
    assert!(
        has_diagnostic(&report, "expects type bool, got string"),
        "{}",
        report.to_text()
    );
    assert!(
        has_diagnostic(&report, "res://assets/missing.png"),
        "{}",
        report.to_text()
    );

    for d in &report.diagnostics {
        if d.message.contains("Rigidbdy") {
            assert_eq!(d.severity, Severity::Warning);
            assert_eq!(d.file, "res://maps/main.mmap");
            assert!(d.line > 0);
        }
        if d.message.contains("masss") || d.message.contains("kinemtaic") {
            assert_eq!(d.severity, Severity::Error);
            assert_eq!(d.file, "res://maps/main.mmap");
            assert!(d.line > 0);
        }
    }

    // Report JSON and text carry the findings.
    let json: serde_json::Value = serde_json::from_str(&report.to_json()).expect("valid json");
    assert_eq!(json["has_errors"], true);
    assert_eq!(
        json["diagnostics"].as_array().unwrap().len(),
        report.diagnostics.len()
    );
    let text = report.to_text();
    assert!(text.contains("res://maps/main.mmap"));
    assert!(text.contains("Did you mean"));
}

#[test]
fn validate_project_clean_has_no_diagnostics() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join("clean.mproj"),
        r#"[project]
format = 2
[project.props]
name = "Clean"
main_map = "res://maps/main.mmap"
"#,
    );
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[component]]
node = "."
type = "Rigidbody"
[component.props]
mass = 2.0
motion_type = "dynamic"

[[node]]
name = "Root"
"#,
    );
    write_file(
        &root.join("assets/thing.masset"),
        r#"[masset]
format = 2
type = "PhysicsMaterial"
[masset.props]
friction = 0.5
"#,
    );

    let report = validate_project(root, &reg);
    assert!(!report.has_errors(), "{}", report.to_text());
    assert!(report.diagnostics.is_empty(), "{}", report.to_text());
}

#[test]
fn validate_project_strict_keys_across_all_formats() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join("strict.mproj"),
        r#"[project]
format = 2
[project.props]
name = "Strict"
main_map = "res://maps/main.mmap"

[[physics]]
tick_rate = 30
"#,
    );
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[component]]
node = "."
type = "Transform"

[[node]]
name = "Root"
colour = "red"
"#,
    );
    write_file(
        &root.join("anim/player.manim"),
        r#"[manimator]
format = 2

[[parameter]]
name = "attack"
[parameter.props]
type = "trigger"

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Idle"
[state.props]
clip = "Idle"

[[transition]]
layer = "Base"
from = "Idle"
to = "Idle"
[transition.props]
conditions = [["attack", ">", 0.5]]
"#,
    );
    write_file(
        &root.join("input/actions.minput"),
        r#"[minput]
format = 2

[[action]]
name = "Player/Jump"
bindings = ["<Keyboard>/space"]
"#,
    );
    write_file(
        &root.join("models/hero.obj.mimport"),
        r#"[mimport]
format = 2
conventions = "unity"
"#,
    );

    let report = validate_project(root, &reg);
    assert!(report.has_errors());
    let text = report.to_text();
    assert!(text.contains("belongs in [physics.props]"), "{text}");
    assert!(text.contains("unknown key \"colour\""), "{text}");
    assert!(
        text.contains("belongs on the [[parameter]] section line"),
        "{text}"
    );
    assert!(text.contains("unknown operator \">\""), "{text}");
    assert!(text.contains("belongs in [action.props]"), "{text}");
    assert!(text.contains("unknown key \"conventions\""), "{text}");
    for d in &report.diagnostics {
        if d.message.contains("belongs") || d.message.contains("unknown key") {
            assert!(d.line > 0, "{}", d.message);
        }
    }
}

#[test]
fn validate_project_scoped_scripts_mschema_and_isolation() {
    let base_reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join(".mercury/scripts.mschema"),
        r#"[mschema]
format = 2

[[script]]
name = "SchemaScript"

[[field]]
script = "SchemaScript"
name = "speed"
[field.props]
default = 60.0
"#,
    );
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[component]]
node = "."
type = "SchemaScript"
[component.props]
speed = 12.5

[[node]]
name = "Root"
"#,
    );

    // Base registry has no scripts -> validate_project auto-loads .mercury/scripts.mschema in a clone.
    let report = validate_project(root, &base_reg);
    assert!(report.diagnostics.is_empty(), "{}", report.to_text());
    // Caller's base_reg was NOT mutated!
    assert!(base_reg.find_component("SchemaScript").is_none());

    // When registry already knows scripts, validate_project does NOT touch .mercury/scripts.mschema.
    let mut reg_with_script = base_reg.clone();
    reg_with_script.register_component(ComponentSchema {
        name: "ExistingScript".to_owned(),
        category: "Scripts".to_owned(),
        description: "already registered".to_owned(),
        is_script: true,
        removable: true,
        fields: Vec::new(),
        methods: Vec::new(),
        from_schema: false,
    });
    let report2 = validate_project(root, &reg_with_script);
    assert!(has_diagnostic(&report2, "SchemaScript"), "{}", report2.to_text());
}

#[test]
fn validate_project_all_real_examples_have_zero_errors() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let examples_root = repo_root().join("examples");

    let example_names = [
        "roll_a_ball",
        "breakout",
        "pong",
        "space_invaders",
        "monkey_ball",
        "cpp_hello",
    ];

    for name in example_names {
        let project_dir = examples_root.join(name);
        assert!(
            project_dir.is_dir(),
            "missing example project dir {}",
            project_dir.display()
        );
        let report = validate_project(&project_dir, &reg);
        assert!(
            !report.has_errors(),
            "example '{name}' reported unexpected errors:\n{}",
            report.to_text()
        );
    }

    // Specifically verify roll_a_ball reports unregistered C++ game script warnings (matches C++ test).
    let rab_report = validate_project(examples_root.join("roll_a_ball"), &reg);
    assert!(
        has_diagnostic(&rab_report, "is not registered"),
        "expected unregistered script warnings for roll_a_ball:\n{}",
        rab_report.to_text()
    );
}

#[test]
fn validate_project_structural_map_and_prefab_checks() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    // Valid prefab with a child node "Mesh".
    write_file(
        &root.join("prefabs/crate.mprefab"),
        r#"[mprefab]
format = 2

[[node]]
name = "Crate"

[[node]]
name = "Mesh"
parent = "."

[[component]]
node = "Mesh"
type = "Transform"
"#,
    );

    // Valid map instancing the prefab and overriding component on prefab child "Crate1/Mesh".
    write_file(
        &root.join("maps/good.mmap"),
        r#"[mmap]
format = 2

[[ext_resource]]
id = "1"
path = "res://prefabs/crate.mprefab"
type = "Prefab"

[[node]]
name = "Root"

[[node]]
name = "Crate1"
parent = "."
instance = { ext = "1" }

[[component]]
node = "Crate1/Mesh"
type = "Transform"
[component.props]
position = { vec3 = [1.0, 2.0, 3.0] }
"#,
    );

    let good_report = validate_project(root, &reg);
    assert!(
        good_report.diagnostics.is_empty(),
        "valid prefab override should have no diagnostics:\n{}",
        good_report.to_text()
    );

    // Broken map: parent after child, duplicate node, missing component node, undeclared ext, bad list elem.
    write_file(
        &root.join("maps/bad.mmap"),
        r#"[mmap]
format = 2

[[node]]
name = "Root"

[[node]]
name = "Child"
parent = "LaterParent"

[[node]]
name = "LaterParent"
parent = "."

[[node]]
name = "LaterParent"
parent = "."

[[component]]
node = "GhostNode"
type = "Transform"

[[component]]
node = "."
type = "MeshRenderer"
[component.props]
material = { ext = "99" }
materials = [42]
"#,
    );

    let bad_report = validate_project(root, &reg);
    let text = bad_report.to_text();
    assert!(bad_report.has_errors());
    assert!(text.contains("parents must come before children"), "{text}");
    assert!(text.contains("duplicate node name \"LaterParent\""), "{text}");
    assert!(text.contains("refers to missing node \"GhostNode\""), "{text}");
    assert!(text.contains("ExtResource(\"99\") is not declared"), "{text}");
    assert!(
        text.contains("field \"materials\"[0] expects type Resource, got int"),
        "{text}"
    );
}

#[test]
fn validate_project_animator_input_traversal_and_unbuilt_cpp() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join("proj.mproj"),
        r#"[project]
format = 2
[project.props]
name = "Proj"
layout_version = 2
main_map = "res://../escape.mmap"
"#,
    );
    write_file(&root.join("Source/game.cc"), "// game code\n");
    write_file(
        &root.join("anim/hero.manim"),
        r#"[manimator]
format = 2

[[parameter]]
name = "speed"
type = "float"

[[layer]]
name = "Base"

[[state]]
layer = "Base"
name = "Idle"
[state.props]
speed_parameter = "speeed"

[[transition]]
layer = "Base"
from = "Idle"
to = "MissingState"
[transition.props]
conditions = [["speed", "greater"]]
"#,
    );
    write_file(
        &root.join("input/controls.minput"),
        r#"[minput]
format = 2

[[action]]
name = "Jump"

[[action]]
name = "Jump"

[[action]]
type = "button"
"#,
    );

    let report = validate_project(root, &reg);
    let text = report.to_text();
    assert!(report.has_errors());
    assert!(text.contains("res://../escape.mmap does not exist"), "{text}");
    assert!(text.contains("has C++ sources but the project file has no [build] target"), "{text}");
    assert!(text.contains("animator parameter \"speeed\" is not declared"), "{text}");
    assert!(text.contains("Did you mean \"speed\"?"), "{text}");
    assert!(text.contains("state \"Idle\" has no clip or motions"), "{text}");
    assert!(text.contains("transition Idle -> MissingState names a missing state"), "{text}");
    assert!(text.contains("missing a threshold value"), "{text}");
    assert!(text.contains("duplicate action \"Jump\""), "{text}");
    assert!(text.contains("action has no name"), "{text}");
}

#[test]
fn merge_scripts_mschema_parses_canonical_cpp_save_schema_output() {
    // Matches the exact canonical section ordering emitted by C++
    // `TypeRegistry::SaveSchema` via `mtext::Write` (`[[asset]]`, `[[field]]`,
    // `[[method]]`, `[[script]]` sorted alphabetically by section tag).
    let cpp_dumped = r#"[mschema]
format = 2
editor_version = "1.0.0"

[[asset]]
description = "Weapon stats"
name = "WeaponData"
[asset.props]
damage = 25

[[field]]
name = "target"
script = "CameraFollow"
[field.props]
default = { path = "" }

[[field]]
name = "player"
script = "GameManager"
[field.props]
default = { path = "Player" }
tooltip = "Node with the PlayerController"

[[field]]
name = "fallLimit"
script = "GameManager"
[field.props]
default = -10.0
tooltip = "Below this height the player is put back at the start"

[[field]]
name = "degreesPerSecond"
script = "Rotator"
[field.props]
default = { vec3 = [15.0, 30.0, 45.0] }

[[method]]
arg = "int"
name = "Collect"
script = "GameManager"

[[script]]
name = "CameraFollow"

[[script]]
name = "GameManager"

[[script]]
name = "Rotator"
"#;

    let mut reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("base schema");
    reg.merge_scripts_mschema_str(cpp_dumped)
        .expect("C++ SaveSchema output must parse with zero errors");

    let gm = reg.find_component("GameManager").expect("GameManager");
    assert!(gm.is_script);
    assert!(gm.from_schema);
    assert_eq!(gm.fields.len(), 2);
    assert_eq!(gm.fields[0].name, "player");
    assert_eq!(gm.fields[0].field_type, FieldType::NodePath);
    assert_eq!(gm.fields[1].name, "fallLimit");
    assert_eq!(gm.fields[1].field_type, FieldType::Float);
    assert_eq!(gm.methods.len(), 1);
    assert_eq!(gm.methods[0].name, "Collect");
    assert_eq!(gm.methods[0].signature, "void Collect(int)");

    let rot = reg.find_component("Rotator").expect("Rotator");
    assert_eq!(rot.fields.len(), 1);
    assert_eq!(rot.fields[0].field_type, FieldType::Vector3);

    let weapon = reg.find_asset_type("WeaponData").expect("WeaponData");
    assert!(weapon.from_schema);
    assert_eq!(weapon.description, "Weapon stats");
    assert_eq!(weapon.fields.len(), 1);
    assert_eq!(weapon.fields[0].name, "damage");
}

#[test]
fn validate_project_accepts_valid_pre_build_commands_and_extra_asset_copies() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join("hooks.mproj"),
        r#"[project]
format = 2
[project.props]
name = "Hooks"
main_map = "res://maps/main.mmap"

[[build]]
[build.props]
target = "hooks"
pre_build_commands = [["cmake", "--build", "native"]]
pre_build_commands_macos = [["/usr/bin/true"]]
pre_build_commands_linux = [["make", "-C", "native"]]
pre_build_commands_windows = [["cmake", "--build", "native", "--config", "Release"]]
extra_asset_copies = [
  { src = "native/out/data.bin", dst = "assets/data.bin" },
  "native/out/strings.json:assets/strings.json"
]
"#,
    );
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[node]]
name = "Root"
"#,
    );

    let report = validate_project(root, &reg);
    assert!(!report.has_errors(), "{}", report.to_text());
    assert!(report.diagnostics.is_empty(), "{}", report.to_text());
}

#[test]
fn validate_project_rejects_invalid_pre_build_and_extra_asset_copies() {
    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();

    write_file(
        &root.join("bad_hooks.mproj"),
        r#"[project]
format = 2
[project.props]
name = "BadHooks"
main_map = "res://maps/main.mmap"

[[build]]
[build.props]
pre_build_commands = [[], ["", "arg"], [123]]
pre_build_commands_macos = "not-an-array"
extra_asset_copies = [
  { src = "/etc/passwd", dst = "assets/a.bin" },
  { src = "../secret.bin", dst = "assets/b.bin" },
  { src = "ok.bin", dst = "../escape.bin" },
  "missing_colon",
  "ok.bin:C:/windows/escape.bin"
]
"#,
    );
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[node]]
name = "Root"
"#,
    );

    let report = validate_project(root, &reg);
    assert!(report.has_errors(), "{}", report.to_text());
    let text = report.to_text();
    assert!(text.contains("pre_build_commands[0] must not be empty"), "{text}");
    assert!(text.contains("pre_build_commands[1][0] must be a non-empty executable"), "{text}");
    assert!(text.contains("pre_build_commands[2][0] must be a string"), "{text}");
    assert!(text.contains("pre_build_commands_macos must be an array"), "{text}");
    assert!(text.contains("extra_asset_copies[0].src \"/etc/passwd\""), "{text}");
    assert!(text.contains("extra_asset_copies[1].src \"../secret.bin\""), "{text}");
    assert!(text.contains("extra_asset_copies[2].dst \"../escape.bin\""), "{text}");
    assert!(text.contains("extra_asset_copies[3]: invalid copy spec \"missing_colon\""), "{text}");
    assert!(text.contains("extra_asset_copies[4]: invalid copy spec"), "{text}");
}

#[cfg(unix)]
#[test]
fn validate_project_rejects_symlink_escape_in_extra_asset_copies() {
    use std::os::unix::fs::symlink;

    let reg = SchemaRegistry::from_json_str(sample_engine_schema_json()).expect("schema");
    let outside = tempfile::tempdir().expect("outside");
    let secret = outside.path().join("secret.txt");
    fs::write(&secret, "secret").unwrap();

    let tmp = tempfile::tempdir().expect("tempdir");
    let root = tmp.path();
    fs::create_dir_all(root.join("native")).unwrap();
    symlink(&secret, root.join("native/leak.txt")).unwrap();

    write_file(
        &root.join("sym.mproj"),
        r#"[project]
format = 2
[project.props]
name = "Sym"
main_map = "res://maps/main.mmap"

[[build]]
[build.props]
extra_asset_copies = [
  { src = "native/leak.txt", dst = "assets/leak.txt" }
]
"#,
    );
    write_file(
        &root.join("maps/main.mmap"),
        r#"[mmap]
format = 2

[[node]]
name = "Root"
"#,
    );

    let report = validate_project(root, &reg);
    assert!(report.has_errors(), "{}", report.to_text());
    assert!(
        report.to_text().contains("traverses a symlink"),
        "{}",
        report.to_text()
    );
}


