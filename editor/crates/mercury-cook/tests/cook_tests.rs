// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use image::{ImageBuffer, Rgba};
use mercury_cook::manifest::{AssetKind, CookManifest, TargetProfile};
use mercury_cook::tier1::{
    PrefabResolver, cook_animator, cook_asset, cook_input_actions, cook_map_from_str, cook_project,
};
use mercury_cook::tier2::uss::{
    TypedStyleValue, cook_uss, find_style_property, parse_style_value,
};
use mercury_cook::tier2::uss_lexer::{
    PSEUDO_ACTIVE, PSEUDO_CHECKED, PSEUDO_DISABLED, PSEUDO_FOCUS, PSEUDO_HOVER, PSEUDO_ROOT,
    parse_selector, tokenize_value,
};
use mercury_cook::tier2::uxml::cook_uxml;
use mercury_cook::tier3::{
    KTX2_SUPERCOMPRESSION_NONE, KTX2_SUPERCOMPRESSION_ZSTD, TextureImportOptions,
    VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, cook_audio, cook_model, cook_texture,
    cook_texture_bytes, parse_ktx2,
};
use mercury_cook::{
    CookError, CookOptions, PackCookedOptions, cook_project_dir, pack_cooked_dir,
    parse_encrypt_key_hex,
};
use mercury_fbs::{
    AnimatorBlendType, AnimatorConditionMode, AnimatorParamType, AntiAliasingMode, EasingMode,
    FsrQuality, InputActionType, LengthUnit, RenderPipeline, SelectorCombinator, StylePropertyId,
    StyleTokenKind, StyleValue, UxmlBindingMode,
    cooked_animator_controller_buffer_has_identifier, cooked_asset_buffer_has_identifier,
    cooked_input_actions_buffer_has_identifier, cooked_map_buffer_has_identifier,
    cooked_project_buffer_has_identifier, cooked_style_sheet_buffer_has_identifier,
    cooked_visual_tree_buffer_has_identifier, fnv1a_64, root_as_cooked_animator_controller,
    root_as_cooked_asset, root_as_cooked_input_actions, root_as_cooked_map, root_as_cooked_project,
    root_as_cooked_style_sheet, root_as_cooked_visual_tree,
};
use mercury_mpack::{PackReader, hash_path};

fn repo_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .to_path_buf()
}

struct MapPrefabResolver(BTreeMap<String, String>);

impl PrefabResolver for MapPrefabResolver {
    fn load_prefab_source(&self, res_path: &str) -> mercury_cook::Result<String> {
        self.0
            .get(res_path)
            .cloned()
            .ok_or_else(|| CookError::PrefabError {
                path: PathBuf::from(res_path),
                message: format!("prefab not found: {res_path}"),
            })
    }
}

// =========================================================================
// Tier 1 Tests
// =========================================================================

#[test]
fn tier1_cook_project_full_fields() {
    let mproj = r#"
[project]
format = 2
editor_version = "1.2.3"
[project.props]
name = "Galactic"
version = "0.9.0"
engine_version = "1.0.0"
layout_version = 2
main_map = "res://Content/Maps/level1.mmap"

[[window]]
[window.props]
title = "Galactic Window"
width = 1920
height = 1080

[[package]]
[package.props]
title = "Galactic Pack"
publisher = "Acme"
version = "1.0.1"
bundle_id = "com.acme.galactic"
description = "Space game"
icon = "res://Content/icon.png"

[[crash_reporting]]
[crash_reporting.props]
enabled = true
sentry_dsn = "https://abc@example.ingest.sentry.io/1"

[[build]]
[build.props]
output = "build"
target = "galactic"
systems_target = "galactic_systems"
defines = ["ENABLE_LOG=1", "FAST_PATH"]
include_dirs = ["Source/Common"]
libraries = ["MyLib"]

[[render]]
[render.props]
renderer = "forward_plus"
fxaa = true
fsr = true
fsr_quality = "high"
render_scale = 0.85
fsr_sharpness = 0.5
post_processing = true
fog_enabled = true
fog_color = { color = [0.1, 0.2, 0.3, 1.0] }
outline_layers = 7
outline_color = { color = [1.0, 0.8, 0.0, 1.0] }
profile = "res://Content/pp.masset"

[[physics]]
[physics.props]
gravity = { vec3 = [0.0, -20.0, 0.0] }
tick_rate = 120
queries_hit_triggers = false

[[import]]
[import.props]
model_convention = "unity"

[[input]]
[input.props]
actions = "res://Content/Input/actions.minput"

[[layers]]
[layers.props]
names = ["Default", "Player", "Enemy"]

[[tags]]
[tags.props]
names = ["Hero", "Boss"]

[[custom_meta]]
flag = true
[custom_meta.props]
greeting = "hello"
"#;

    let bytes = cook_project(mproj, Path::new("galactic.mproj")).unwrap();
    assert!(cooked_project_buffer_has_identifier(&bytes));
    let p = root_as_cooked_project(&bytes).unwrap();
    assert_eq!(p.format_version(), 2);
    assert_eq!(p.editor_version(), Some("1.2.3"));
    assert_eq!(p.name(), Some("Galactic"));
    assert_eq!(p.version(), Some("0.9.0"));
    assert_eq!(
        p.main_map().and_then(|r| r.debug_path()),
        Some("res://Content/Maps/level1.mmap")
    );
    assert_eq!(
        p.main_map().unwrap().path_hash(),
        fnv1a_64(b"res://Content/Maps/level1.mmap")
    );

    let w = p.window().unwrap();
    assert_eq!(w.title(), Some("Galactic Window"));
    assert_eq!(w.width(), 1920);
    assert_eq!(w.height(), 1080);

    let pkg = p.package().unwrap();
    assert_eq!(pkg.bundle_id(), Some("com.acme.galactic"));
    assert_eq!(
        pkg.icon().and_then(|r| r.debug_path()),
        Some("res://Content/icon.png")
    );

    let cr = p.crash_reporting().unwrap();
    assert!(cr.enabled());
    assert_eq!(cr.sentry_dsn(), Some("https://abc@example.ingest.sentry.io/1"));

    let b = p.build().unwrap();
    assert_eq!(b.target(), Some("galactic"));
    assert_eq!(b.defines().unwrap().len(), 2);

    let r = p.render().unwrap();
    assert_eq!(r.pipeline(), RenderPipeline::ForwardPlus);
    // Legacy `fxaa = true` maps to Fxaa when `anti_aliasing` is omitted
    assert_eq!(r.anti_aliasing(), AntiAliasingMode::Fxaa);
    assert!(r.fsr());
    assert_eq!(r.fsr_quality(), FsrQuality::High);
    assert!((r.render_scale() - 0.85).abs() < 1e-5);
    assert_eq!(r.outline_layers(), 7);
    assert_eq!(
        r.profile().and_then(|x| x.debug_path()),
        Some("res://Content/pp.masset")
    );

    let phys = p.physics().unwrap();
    assert_eq!(phys.tick_rate(), 120);
    assert!(!phys.queries_hit_triggers());
    assert_eq!(phys.gravity().unwrap().y(), -20.0);

    assert_eq!(
        p.import_settings().and_then(|i| i.model_convention()),
        Some("unity")
    );
    assert_eq!(
        p.input_actions().and_then(|i| i.debug_path()),
        Some("res://Content/Input/actions.minput")
    );
    assert_eq!(p.layers().unwrap().len(), 3);
    assert_eq!(p.tags().unwrap().get(1), "Boss");
    let extra = p.extra_sections().unwrap();
    assert_eq!(extra.len(), 1);
    assert_eq!(extra.get(0).tag(), Some("custom_meta"));
}

#[test]
fn tier1_cook_map_nested_prefab_expansion_and_overrides() {
    let weapon_prefab = r#"
[mprefab]
format = 2

[[node]]
name = "Weapon"

[[component]]
node = "."
type = "Transform"
[component.props]
position = { vec3 = [1.0, 0.0, 0.0] }

[[component]]
node = "."
type = "Damage"
[component.props]
amount = 10
owner = { path = "." }
"#;

    let enemy_prefab = r#"
[mprefab]
format = 2

[[ext_resource]]
id = "1"
path = "res://Prefabs/Weapon.mprefab"
type = "Prefab"

[[ext_resource]]
id = "2"
path = "res://Assets/enemy.masset"
type = "Material"

[[node]]
name = "Enemy"
tag = "Enemy"
layer = 2

[[node]]
name = "Hand"
parent = "."
instance = { ext = "1" }

[[component]]
node = "."
type = "Transform"
[component.props]
position = { vec3 = [0.0, 1.0, 0.0] }

[[component]]
node = "."
type = "MeshRenderer"
[component.props]
material = { ext = "2" }

[[component]]
node = "."
type = "AudioSource"
[component.props]
volume = 0.5
"#;

    let main_map = r#"
[mmap]
format = 2

[[ext_resource]]
id = "1"
path = "res://Prefabs/Enemy.mprefab"
type = "Prefab"

[[node]]
name = "Root"

[[node]]
name = "Boss"
parent = "."
instance = { ext = "1" }
tag = "Boss"

[[node]]
name = "Hand"
parent = "Boss"
active = false

[[component]]
node = "Boss"
type = "Transform"
[component.props]
position = { vec3 = [5.0, 2.0, 0.0] }

[[component]]
node = "Boss"
type = "AudioSource"
removed = true

[[component]]
node = "Boss/Hand"
type = "Damage"
[component.props]
amount = 99
"#;

    let mut prefabs = BTreeMap::new();
    prefabs.insert(
        "res://Prefabs/Weapon.mprefab".to_owned(),
        weapon_prefab.to_owned(),
    );
    prefabs.insert(
        "res://Prefabs/Enemy.mprefab".to_owned(),
        enemy_prefab.to_owned(),
    );
    let resolver = MapPrefabResolver(prefabs);

    let out = cook_map_from_str(main_map, Path::new("main.mmap"), &resolver).unwrap();
    assert!(!out.is_prefab);
    assert_eq!(out.node_count, 3); // Root, Boss, Boss/Hand
    assert_eq!(
        out.prefab_dependencies,
        vec![
            "res://Prefabs/Enemy.mprefab".to_owned(),
            "res://Prefabs/Weapon.mprefab".to_owned()
        ]
    );

    assert!(cooked_map_buffer_has_identifier(&out.bytes));
    let map = root_as_cooked_map(&out.bytes).unwrap();
    let nodes = map.nodes().unwrap();
    assert_eq!(nodes.len(), 3);

    // Pre-order indices: 0 = Root (-1), 1 = Boss (0), 2 = Hand (1)
    let n0 = nodes.get(0);
    assert_eq!(n0.name(), Some("Root"));
    assert_eq!(n0.parent_idx(), -1);

    let n1 = nodes.get(1);
    assert_eq!(n1.name(), Some("Boss"));
    assert_eq!(n1.parent_idx(), 0);
    assert_eq!(n1.tag(), Some("Boss")); // overridden from "Enemy"
    assert_eq!(n1.layer(), 2); // inherited from prefab
    assert_eq!(
        n1.prefab().and_then(|r| r.debug_path()),
        Some("res://Prefabs/Enemy.mprefab")
    );
    assert!(!n1.from_prefab());
    // AudioSource was removed, leaving Transform (overridden position) + MeshRenderer (resolved ext_resource)
    let comps1 = n1.components().unwrap();
    assert_eq!(comps1.len(), 2);
    assert_eq!(comps1.get(0).type_name(), Some("Transform"));
    assert_eq!(comps1.get(0).type_hash(), fnv1a_64(b"Transform"));
    let pos = comps1
        .get(0)
        .properties()
        .unwrap()
        .get(0)
        .value_as_vec_3_value()
        .unwrap()
        .v()
        .unwrap();
    assert_eq!(pos.x(), 5.0);
    assert_eq!(pos.y(), 2.0);
    assert_eq!(comps1.get(1).type_name(), Some("MeshRenderer"));
    let mat_ref = comps1
        .get(1)
        .properties()
        .unwrap()
        .get(0)
        .value_as_resource_ref()
        .unwrap();
    assert_eq!(mat_ref.debug_path(), Some("res://Assets/enemy.masset"));

    let n2 = nodes.get(2);
    assert_eq!(n2.name(), Some("Hand"));
    assert_eq!(n2.parent_idx(), 1);
    assert!(n2.from_prefab());
    assert!(!n2.active()); // overridden on prefab child
    let dmg = n2.components().unwrap().get(1);
    assert_eq!(dmg.type_name(), Some("Damage"));
    let props = dmg.properties().unwrap();
    let mut amount = None;
    let mut owner_path = None;
    for i in 0..props.len() {
        let p = props.get(i);
        match p.key() {
            Some("amount") => amount = Some(p.value_as_int_value().unwrap().v()),
            Some("owner") => owner_path = p.value_as_node_path_value().unwrap().path(),
            _ => {}
        }
    }
    assert_eq!(amount, Some(99));
    // Rebased through Weapon -> Enemy/Hand -> Boss/Hand!
    assert_eq!(owner_path, Some("Boss/Hand"));
}

#[test]
fn tier1_cook_map_rejects_circular_prefab() {
    let a = r#"
[mprefab]
format = 2
[[node]]
name = "A"
[[node]]
name = "Child"
parent = "."
instance = { res = "res://B.mprefab" }
"#;
    let b = r#"
[mprefab]
format = 2
[[node]]
name = "B"
[[node]]
name = "Loop"
parent = "."
instance = { res = "res://A.mprefab" }
"#;
    let mut prefabs = BTreeMap::new();
    prefabs.insert("res://A.mprefab".to_owned(), a.to_owned());
    prefabs.insert("res://B.mprefab".to_owned(), b.to_owned());
    let resolver = MapPrefabResolver(prefabs);

    let err = cook_map_from_str(a, Path::new("A.mprefab"), &resolver).unwrap_err();
    assert!(matches!(err, CookError::PrefabError { .. }));
}

#[test]
fn tier1_cook_asset_animator_and_input() {
    // .masset
    let masset = r#"
[masset]
format = 2
type = "Material"
[masset.props]
color = { color = [0.2, 0.4, 0.6, 1.0] }
roughness = 0.35
texture = { res = "res://Textures/albedo.png" }
"#;
    let aout = cook_asset(masset, "res://Assets/mat.masset", Path::new("mat.masset")).unwrap();
    assert!(cooked_asset_buffer_has_identifier(&aout.bytes));
    assert_eq!(aout.dependencies, vec!["res://Textures/albedo.png"]);
    let asset = root_as_cooked_asset(&aout.bytes).unwrap();
    assert_eq!(asset.type_name(), Some("Material"));
    assert_eq!(asset.type_hash(), fnv1a_64(b"Material"));
    assert_eq!(asset.dependencies().unwrap().len(), 1);

    // .manim
    let manim = r#"
[manim]
format = 2

[[model]]
[model.props]
model = { res = "res://Models/hero.glb" }
loop_clips = ["Idle", "Run"]
root_motion_node = "Hips"

[[parameter]]
name = "Speed"
type = "float"
default = 0.0

[[parameter]]
name = "Jump"
type = "trigger"

[[layer]]
name = "Base"
[layer.props]
weight = 1.0
blending = "override"
entry_pos = { vec2 = [10.0, 20.0] }

[[state]]
layer = "Base"
name = "Locomotion"
default = true
[state.props]
blend = "1d"
parameter = "Speed"
motions = [["Idle", 0.0], ["Run", 5.0, 0.0, 0.0, 1.2]]
editor_pos = [100.0, 200.0]

[[state]]
layer = "Base"
name = "Air"
[state.props]
clip = "JumpClip"

[[transition]]
layer = "Base"
from = "Any State"
to = "Air"
[transition.props]
duration = 0.1
conditions = [["Jump", "if"], ["Speed", "greater", 0.5]]
"#;
    let anim_out = cook_animator(manim, Path::new("hero.manim")).unwrap();
    assert!(cooked_animator_controller_buffer_has_identifier(&anim_out.bytes));
    assert_eq!(
        anim_out.model_dependency.as_deref(),
        Some("res://Models/hero.glb")
    );
    let ctrl = root_as_cooked_animator_controller(&anim_out.bytes).unwrap();
    assert!(!ctrl.loop_all());
    assert_eq!(ctrl.loop_clips().unwrap().len(), 2);
    assert_eq!(ctrl.root_motion_node(), Some("Hips"));
    assert_eq!(ctrl.parameters().unwrap().len(), 2);
    assert_eq!(
        ctrl.parameters().unwrap().get(1).param_type(),
        AnimatorParamType::Trigger
    );
    let layer = ctrl.layers().unwrap().get(0);
    assert_eq!(layer.name(), Some("Base"));
    assert!(layer.has_entry_pos());
    assert_eq!(layer.states().unwrap().get(0).blend(), AnimatorBlendType::Blend1D);
    assert_eq!(layer.states().unwrap().get(0).motions().unwrap().len(), 2);
    let tr = layer.transitions().unwrap().get(0);
    assert_eq!(tr.from_state(), -1); // Any State
    assert_eq!(tr.to_state(), 1);
    let conds = tr.conditions().unwrap();
    assert_eq!(conds.get(0).parameter_idx(), 1); // Jump
    assert_eq!(conds.get(1).parameter_idx(), 0); // Speed
    assert_eq!(conds.get(1).mode(), AnimatorConditionMode::Greater);

    // .minput
    let minput = r#"
[minput]
format = 2
class = "PlayerInput"
header = "res://Source/Generated/game_input.h"

[[map]]
name = "Gameplay"

[[action]]
name = "Gameplay/Move"
type = "value"
control = "vector2"
[action.props]
bindings = ["<Gamepad>/leftStick"]
composites = [["2DVector", ["<Keyboard>/w"], ["<Keyboard>/s"], ["<Keyboard>/a"], ["<Keyboard>/d"]]]

[[action]]
name = "Gameplay/Look"
type = "passthrough"
control = "vector2"
[action.props]
bindings = ["<Mouse>/delta"]
"#;
    let inp_bytes = cook_input_actions(minput, Path::new("actions.minput")).unwrap();
    assert!(cooked_input_actions_buffer_has_identifier(&inp_bytes));
    let inp = root_as_cooked_input_actions(&inp_bytes).unwrap();
    assert_eq!(inp.class_name(), Some("PlayerInput"));
    assert_eq!(inp.maps().unwrap().get(0), "Gameplay");
    assert_eq!(inp.actions().unwrap().len(), 2);
    assert_eq!(
        inp.actions().unwrap().get(0).action_type(),
        InputActionType::Value
    );
    assert!(inp.actions().unwrap().get(0).vector2());
    assert_eq!(
        inp.actions().unwrap().get(1).action_type(),
        InputActionType::PassThrough
    );
}

// =========================================================================
// Tier 2 Tests (UXML & USS)
// =========================================================================

#[test]
fn tier2_uss_selectors_specificity_and_pseudos() {
    let s1 = parse_selector("#hud > Label.title.bold:hover:enabled").unwrap();
    assert_eq!(s1.parts.len(), 2);
    assert_eq!(s1.combinators, vec![mercury_cook::tier2::uss_lexer::Combinator::Child]);
    assert_eq!(s1.parts[0].name, "hud");
    assert_eq!(s1.parts[1].type_name, "Label");
    assert_eq!(s1.parts[1].classes, vec!["title", "bold"]);
    assert_eq!(s1.parts[1].pseudo, PSEUDO_HOVER);
    assert_eq!(s1.parts[1].not_pseudo, PSEUDO_DISABLED);
    // 1 id (10000) + 4 classes/pseudos (2 classes + :hover + :enabled = 400) + 1 type (1) = 10401
    assert_eq!(s1.specificity, 10_401);

    let s2 = parse_selector(":root .panel Button:active:focus:checked:disabled:inactive").unwrap();
    assert_eq!(s2.parts.len(), 3);
    assert_eq!(s2.parts[0].pseudo, PSEUDO_ROOT);
    assert_eq!(
        s2.parts[2].pseudo,
        PSEUDO_ACTIVE | PSEUDO_FOCUS | PSEUDO_CHECKED | PSEUDO_DISABLED
    );
    assert_eq!(s2.parts[2].not_pseudo, PSEUDO_ACTIVE);
    // 0 ids + (1 root + 1 .panel + 4 pseudo + 1 not_pseudo = 7)*100 + 1 Button = 701
    assert_eq!(s2.specificity, 701);

    let s3 = parse_selector("*").unwrap();
    assert_eq!(s3.specificity, 0);
}

#[test]
fn tier2_uss_all_75_style_properties() {
    // Verify EVERY SINGLE StylePropertyId (0..=74) maps from its USS name and parses a valid typed value!
    let cases: &[(StylePropertyId, &str, &str)] = &[
        (StylePropertyId::Width, "width", "120px"),
        (StylePropertyId::Height, "height", "50%"),
        (StylePropertyId::MinWidth, "min-width", "10px"),
        (StylePropertyId::MinHeight, "min-height", "auto"),
        (StylePropertyId::MaxWidth, "max-width", "none"),
        (StylePropertyId::MaxHeight, "max-height", "400px"),
        (StylePropertyId::FlexDirection, "flex-direction", "row-reverse"),
        (StylePropertyId::FlexWrap, "flex-wrap", "wrap"),
        (StylePropertyId::FlexGrow, "flex-grow", "2"),
        (StylePropertyId::FlexShrink, "flex-shrink", "0.5"),
        (StylePropertyId::FlexBasis, "flex-basis", "30%"),
        (StylePropertyId::AlignItems, "align-items", "center"),
        (StylePropertyId::AlignContent, "align-content", "space-between"),
        (StylePropertyId::AlignSelf, "align-self", "flex-end"),
        (StylePropertyId::JustifyContent, "justify-content", "space-evenly"),
        (StylePropertyId::Position, "position", "absolute"),
        (StylePropertyId::Left, "left", "12px"),
        (StylePropertyId::Top, "top", "5%"),
        (StylePropertyId::Right, "right", "0"),
        (StylePropertyId::Bottom, "bottom", "auto"),
        (StylePropertyId::MarginLeft, "margin-left", "4px"),
        (StylePropertyId::MarginTop, "margin-top", "8px"),
        (StylePropertyId::MarginRight, "margin-right", "12px"),
        (StylePropertyId::MarginBottom, "margin-bottom", "16px"),
        (StylePropertyId::PaddingLeft, "padding-left", "1px"),
        (StylePropertyId::PaddingTop, "padding-top", "2px"),
        (StylePropertyId::PaddingRight, "padding-right", "3px"),
        (StylePropertyId::PaddingBottom, "padding-bottom", "4px"),
        (StylePropertyId::BorderLeftWidth, "border-left-width", "1px"),
        (StylePropertyId::BorderTopWidth, "border-top-width", "2px"),
        (StylePropertyId::BorderRightWidth, "border-right-width", "3px"),
        (StylePropertyId::BorderBottomWidth, "border-bottom-width", "4px"),
        (StylePropertyId::BorderLeftColor, "border-left-color", "#f00"),
        (StylePropertyId::BorderTopColor, "border-top-color", "#00ff00"),
        (StylePropertyId::BorderRightColor, "border-right-color", "rgba(0, 0, 255, 0.5)"),
        (StylePropertyId::BorderBottomColor, "border-bottom-color", "rebeccapurple"),
        (StylePropertyId::BorderTopLeftRadius, "border-top-left-radius", "6px"),
        (StylePropertyId::BorderTopRightRadius, "border-top-right-radius", "6px"),
        (StylePropertyId::BorderBottomRightRadius, "border-bottom-right-radius", "6px"),
        (StylePropertyId::BorderBottomLeftRadius, "border-bottom-left-radius", "6px"),
        (StylePropertyId::BackgroundColor, "background-color", "transparent"),
        (StylePropertyId::BackgroundImage, "background-image", "url(\"../img/bg.png\")"),
        (StylePropertyId::BackgroundImageTintColor, "-unity-background-image-tint-color", "white"),
        (StylePropertyId::BackgroundScaleMode, "-unity-background-scale-mode", "scale-to-fit"),
        (StylePropertyId::SliceLeft, "-unity-slice-left", "8"),
        (StylePropertyId::SliceTop, "-unity-slice-top", "8"),
        (StylePropertyId::SliceRight, "-unity-slice-right", "8"),
        (StylePropertyId::SliceBottom, "-unity-slice-bottom", "8"),
        (StylePropertyId::SliceScale, "-unity-slice-scale", "1.5"),
        (StylePropertyId::Color, "color", "#112233cc"),
        (StylePropertyId::FontSize, "font-size", "24px"),
        (StylePropertyId::Font, "-unity-font-definition", "resource(\"Fonts/Inter.ttf\")"),
        (StylePropertyId::FontStyle, "-unity-font-style", "bold-and-italic"),
        (StylePropertyId::TextAlign, "-unity-text-align", "middle-center"),
        (StylePropertyId::WhiteSpace, "white-space", "pre-wrap"),
        (StylePropertyId::TextOverflow, "text-overflow", "ellipsis"),
        (StylePropertyId::LetterSpacing, "letter-spacing", "1.5px"),
        (StylePropertyId::WordSpacing, "word-spacing", "4px"),
        (StylePropertyId::ParagraphSpacing, "-unity-paragraph-spacing", "10px"),
        (StylePropertyId::TextOutlineWidth, "-unity-text-outline-width", "2px"),
        (StylePropertyId::TextOutlineColor, "-unity-text-outline-color", "black"),
        (StylePropertyId::TextShadow, "text-shadow", "2px 3px 4px rgba(0, 0, 0, 0.5)"),
        (StylePropertyId::Opacity, "opacity", "75%"),
        (StylePropertyId::Display, "display", "none"),
        (StylePropertyId::Visibility, "visibility", "hidden"),
        (StylePropertyId::Overflow, "overflow", "hidden"),
        (StylePropertyId::Translate, "translate", "-50% 10px"),
        (StylePropertyId::Scale, "scale", "1.2 0.8"),
        (StylePropertyId::Rotate, "rotate", "0.25turn"),
        (StylePropertyId::TransformOrigin, "transform-origin", "top left"),
        (StylePropertyId::TransitionProperty, "transition-property", "opacity, scale"),
        (StylePropertyId::TransitionDuration, "transition-duration", "250ms, 0.5s"),
        (StylePropertyId::TransitionTimingFunction, "transition-timing-function", "ease-out, ease-out-back"),
        (StylePropertyId::TransitionDelay, "transition-delay", "0s, 100ms"),
        (StylePropertyId::Cursor, "cursor", "pointer"),
    ];

    assert_eq!(cases.len(), 75, "must cover all 75 StylePropertyId variants");
    let mut seen_ids = std::collections::BTreeSet::new();
    for &(expected_id, name, val_text) in cases {
        assert!(seen_ids.insert(expected_id.0), "duplicate property id {expected_id:?}");
        assert_eq!(
            find_style_property(name),
            Some(expected_id),
            "name mismatch for {name}"
        );
        let toks = tokenize_value(val_text);
        let parsed = parse_style_value(expected_id, &toks, "res://ui/hud.uss")
            .unwrap_or_else(|| panic!("failed to parse {name}: {val_text}"));
        if expected_id == StylePropertyId::BackgroundImage {
            assert_eq!(
                parsed,
                TypedStyleValue::Background("res://img/bg.png".to_owned())
            );
        }
        if expected_id == StylePropertyId::Font {
            assert_eq!(
                parsed,
                TypedStyleValue::Font("res://Fonts/Inter.ttf".to_owned())
            );
        }
        if expected_id == StylePropertyId::Rotate {
            assert_eq!(parsed, TypedStyleValue::Rotate(90.0));
        }
        if expected_id == StylePropertyId::Opacity {
            assert_eq!(parsed, TypedStyleValue::Float(0.75));
        }
        if expected_id == StylePropertyId::Cursor {
            assert_eq!(parsed, TypedStyleValue::Enum(2));
        }
    }

    // Verify all 11 USS cursor keywords map 1:1 to C++ CursorStyle enum values and cook to MUSS.
    let cursor_keywords = [
        "auto",
        "default",
        "pointer",
        "text",
        "crosshair",
        "move",
        "ew-resize",
        "ns-resize",
        "nwse-resize",
        "nesw-resize",
        "not-allowed",
    ];
    for (idx, kw) in cursor_keywords.iter().enumerate() {
        let toks = tokenize_value(kw);
        assert_eq!(
            parse_style_value(StylePropertyId::Cursor, &toks, "res://ui/hud.uss"),
            Some(TypedStyleValue::Enum(idx as i32)),
            "cursor keyword mismatch for {kw}"
        );
    }
    let cooked = cook_uss(
        ".btn:hover { cursor: pointer; }",
        "res://ui/btn.uss",
        Path::new("ui/btn.uss"),
    )
    .expect("cook_uss cursor rule");
    let sheet = root_as_cooked_style_sheet(&cooked.bytes).unwrap();
    let decls = sheet.rules().unwrap().get(0).declarations().unwrap();
    assert_eq!(decls.len(), 1);
    let d = decls.get(0);
    assert_eq!(d.property_id(), StylePropertyId::Cursor);
    assert_eq!(d.value_type(), StyleValue::StyleEnumValue);
    assert_eq!(d.value_as_style_enum_value().unwrap().v(), 2);
}

#[test]
fn tier2_cook_uss_and_uxml_full_features() {
    let uss = r#"
@import url("base.uss");

:root {
    --accent: #33CCFF;
}

#score > Label.value:hover {
    color: var(--accent, #ffffff);
    margin: 4px 8px;
    transition: opacity 200ms ease-out-back, scale 0.15s linear;
    opacity: inherit;
    width: initial;
}
"#;

    let uss_out = cook_uss(uss, "res://ui/hud.uss", Path::new("hud.uss")).unwrap();
    assert!(cooked_style_sheet_buffer_has_identifier(&uss_out.bytes));
    assert_eq!(uss_out.imports, vec!["res://ui/base.uss"]);
    let sheet = root_as_cooked_style_sheet(&uss_out.bytes).unwrap();
    assert_eq!(sheet.rules().unwrap().len(), 2);

    // Rule 0: :root custom variable
    let r0 = sheet.rules().unwrap().get(0);
    assert_eq!(r0.var_declarations().unwrap().len(), 1);
    let vd0 = r0.var_declarations().unwrap().get(0);
    assert_eq!(vd0.property(), Some("--accent"));
    assert_eq!(vd0.tokens().unwrap().get(0).kind(), StyleTokenKind::Hash);

    // Rule 1: var() declaration + expanded margin (4) + expanded transition (4) + inherit + initial
    let r1 = sheet.rules().unwrap().get(1);
    let sel = r1.selectors().unwrap().get(0);
    assert_eq!(sel.combinators().unwrap().get(0), SelectorCombinator::Child);
    assert_eq!(sel.specificity(), 10_201); // #score(10000) + .value(100) + :hover(100) + Label(1)

    let var_decls = r1.var_declarations().unwrap();
    assert_eq!(var_decls.len(), 1);
    assert_eq!(var_decls.get(0).property(), Some("color"));
    let vtoks = var_decls.get(0).tokens().unwrap();
    assert_eq!(vtoks.get(0).kind(), StyleTokenKind::Function);
    assert_eq!(vtoks.get(0).text(), Some("var"));
    assert_eq!(vtoks.get(1).depth(), 1);
    assert_eq!(vtoks.get(1).text(), Some("--accent"));

    let decls = r1.declarations().unwrap();
    assert_eq!(decls.len(), 10); // 4 margin + 4 transition + opacity(inherit) + width(initial)
    let mut saw_inherit = false;
    let mut saw_initial = false;
    let mut saw_easing = false;
    for i in 0..decls.len() {
        let d = decls.get(i);
        if d.property_id() == StylePropertyId::Opacity {
            assert_eq!(d.value_type(), StyleValue::StyleInheritValue);
            saw_inherit = true;
        }
        if d.property_id() == StylePropertyId::Width {
            assert_eq!(d.value_type(), StyleValue::StyleInitialValue);
            saw_initial = true;
        }
        if d.property_id() == StylePropertyId::TransitionTimingFunction {
            let modes = d.value_as_style_easing_list_value().unwrap().modes().unwrap();
            assert_eq!(modes.get(0), EasingMode::EaseOutBack);
            assert_eq!(modes.get(1), EasingMode::Linear);
            saw_easing = true;
        }
    }
    assert!(saw_inherit && saw_initial && saw_easing);

    // UXML with templates, stylesheets, inline styles, bindings, overrides
    let uxml = r#"
<ui:UXML xmlns:ui="Mercury.UI">
    <Style src="hud.uss" />
    <ui:Template name="Card" src="card.uxml" />
    <ui:VisualElement name="root" style="width: 100%; padding: 10px;">
        <ui:Label name="score" text="0">
            <Bindings>
                <ui:DataBinding property="text" data-source-path="score" binding-mode="TwoWay" />
            </Bindings>
        </ui:Label>
        <ui:Instance template="Card">
            <ui:AttributeOverrides element-name="title" text="Player 1" />
        </ui:Instance>
    </ui:VisualElement>
</ui:UXML>
"#;
    let uxml_out = cook_uxml(uxml, "res://ui/hud.uxml", Path::new("hud.uxml")).unwrap();
    assert!(cooked_visual_tree_buffer_has_identifier(&uxml_out.bytes));
    let tree = root_as_cooked_visual_tree(&uxml_out.bytes).unwrap();
    assert_eq!(tree.templates().unwrap().len(), 1);
    assert_eq!(tree.templates().unwrap().get(0).name(), Some("Card"));
    assert_eq!(
        tree.templates()
            .unwrap()
            .get(0)
            .src()
            .and_then(|r| r.debug_path()),
        Some("res://ui/card.uxml")
    );
    let nodes = tree.nodes().unwrap();
    assert_eq!(nodes.len(), 4); // UXML, VisualElement, Label, Instance
    assert_eq!(nodes.get(0).parent_idx(), -1);
    assert_eq!(nodes.get(0).type_name(), Some("UXML"));
    assert_eq!(
        nodes
            .get(0)
            .style_sheets()
            .unwrap()
            .get(0)
            .debug_path(),
        Some("res://ui/hud.uss")
    );
    let ve = nodes.get(1);
    assert_eq!(ve.parent_idx(), 0);
    // width + 4 expanded padding declarations = 5 inline_style declarations
    let inline = ve.inline_style().unwrap();
    assert_eq!(inline.len(), 5);
    assert_eq!(inline.get(0).property_id(), StylePropertyId::Width);
    assert_eq!(
        inline
            .get(0)
            .value_as_style_length_value()
            .unwrap()
            .v()
            .unwrap()
            .unit(),
        LengthUnit::Percent
    );
    let lbl = nodes.get(2);
    assert_eq!(lbl.parent_idx(), 1);
    let b0 = lbl.bindings().unwrap().get(0);
    assert_eq!(b0.property(), Some("text"));
    assert_eq!(b0.data_source_path(), Some("score"));
    assert_eq!(b0.mode(), UxmlBindingMode::TwoWay);
    let inst = nodes.get(3);
    assert_eq!(inst.parent_idx(), 1);
    assert_eq!(inst.overrides().unwrap().get(0).element_name(), Some("title"));
}

// =========================================================================
// Tier 3 Tests (Textures KTX2, Audio, Models)
// =========================================================================

#[test]
fn tier3_texture_ktx2_mipmaps_and_mimport() {
    // Build a 16x8 synthetic RGBA PNG
    let img: ImageBuffer<Rgba<u8>, Vec<u8>> = ImageBuffer::from_fn(16, 8, |x, y| {
        Rgba([(x * 16) as u8, (y * 32) as u8, 128, 255])
    });
    let mut png_bytes = Vec::new();
    let mut cursor = std::io::Cursor::new(&mut png_bytes);
    image::DynamicImage::ImageRgba8(img)
        .write_to(&mut cursor, image::ImageFormat::Png)
        .unwrap();

    // Default: SRGB + Zstd + full mip chain (16x8 -> 8x4 -> 4x2 -> 2x1 -> 1x1 = 5 mips)
    let out = cook_texture_bytes(&png_bytes, TextureImportOptions::default(), Path::new("t.png"))
        .unwrap();
    assert_eq!(out.metadata.width, 16);
    assert_eq!(out.metadata.height, 8);
    assert_eq!(out.metadata.mip_levels, 5);
    assert_eq!(out.metadata.vk_format, VK_FORMAT_R8G8B8A8_SRGB);
    assert_eq!(out.metadata.supercompression, KTX2_SUPERCOMPRESSION_ZSTD);

    let ktx = parse_ktx2(&out.bytes).unwrap();
    assert_eq!(ktx.width, 16);
    assert_eq!(ktx.height, 8);
    assert_eq!(ktx.face_count, 1);
    assert_eq!(ktx.level_count, 5);
    assert_eq!(ktx.dfd_length, 92);

    // Verify every mip decompresses via Zstd to exact expected byte size
    let expected_dims = [(16u64, 8u64), (8, 4), (4, 2), (2, 1), (1, 1)];
    for (i, &(w, h)) in expected_dims.iter().enumerate() {
        let lvl = ktx.levels[i];
        assert_eq!(lvl.uncompressed_byte_length, w * h * 4);
        let slice = &out.bytes[lvl.byte_offset as usize..(lvl.byte_offset + lvl.byte_length) as usize];
        let decoded = zstd::bulk::decompress(slice, lvl.uncompressed_byte_length as usize).unwrap();
        assert_eq!(decoded.len() as u64, w * h * 4);
    }

    // Test `.mimport` override: linear (UNORM), uncompressed, no mipmaps
    let tmp = tempfile::tempdir().unwrap();
    let tex_path = tmp.path().join("normal.png");
    fs::write(&tex_path, &png_bytes).unwrap();
    fs::write(
        tmp.path().join("normal.png.mimport"),
        "[mimport]\nformat = 2\n[mimport.props]\ncolor_space = \"linear\"\ngenerate_mipmaps = false\ncompression = \"none\"\n",
    )
    .unwrap();

    let out2 = cook_texture(&tex_path).unwrap();
    assert_eq!(out2.metadata.vk_format, VK_FORMAT_R8G8B8A8_UNORM);
    assert_eq!(out2.metadata.mip_levels, 1);
    assert_eq!(out2.metadata.supercompression, KTX2_SUPERCOMPRESSION_NONE);
    let ktx2 = parse_ktx2(&out2.bytes).unwrap();
    assert_eq!(ktx2.levels.len(), 1);
    assert_eq!(ktx2.levels[0].byte_length, 16 * 8 * 4);
}

#[test]
fn tier3_hdr_skybox_cooks_to_rgba16f_ktx2() {
    use mercury_cook::tier3::VK_FORMAT_R16G16B16A16_SFLOAT;

    // Synthesize a minimal uncompressed Radiance RGBE (.hdr) 4x2 panorama with HDR values > 1.0.
    // RGBE encoding: value = (m + 0.5) / 256 * 2^(e - 128).
    // For R=2.0 -> e=130, m=128 -> (128.5/256)*4 = 2.0078125; G=0.5 -> m=32; B=0.25 -> m=16.
    let mut hdr = b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 4\n".to_vec();
    for _ in 0..(4 * 2) {
        hdr.extend_from_slice(&[128u8, 32u8, 16u8, 130u8]);
    }

    let tmp = tempfile::tempdir().unwrap();
    let hdr_path = tmp.path().join("skybox.hdr");
    fs::write(&hdr_path, &hdr).unwrap();

    let out = cook_texture(&hdr_path).expect("cook_texture(.hdr) should succeed");
    assert_eq!(out.metadata.width, 4);
    assert_eq!(out.metadata.height, 2);
    assert_eq!(out.metadata.mip_levels, 1);
    assert_eq!(out.metadata.vk_format, VK_FORMAT_R16G16B16A16_SFLOAT);
    assert_eq!(out.metadata.supercompression, KTX2_SUPERCOMPRESSION_ZSTD);

    let ktx = parse_ktx2(&out.bytes).unwrap();
    assert_eq!(ktx.width, 4);
    assert_eq!(ktx.height, 2);
    assert_eq!(ktx.vk_format, VK_FORMAT_R16G16B16A16_SFLOAT);
    assert_eq!(ktx.levels.len(), 1);
    let lvl = ktx.levels[0];
    assert_eq!(lvl.uncompressed_byte_length, 4 * 2 * 8);
    let slice = &out.bytes[lvl.byte_offset as usize..(lvl.byte_offset + lvl.byte_length) as usize];
    let raw = zstd::bulk::decompress(slice, lvl.uncompressed_byte_length as usize).unwrap();
    assert_eq!(raw.len(), 4 * 2 * 8);

    // Check first pixel's R (half ~2.0, exponent 0x4000) and A (half 1.0 == 0x3C00).
    let r_half = u16::from_le_bytes([raw[0], raw[1]]);
    let a_half = u16::from_le_bytes([raw[6], raw[7]]);
    assert_eq!(a_half, 0x3C00, "expected alpha = 1.0f16 (0x3C00)");
    assert!(
        (0x4000..=0x4010).contains(&r_half),
        "expected HDR R ~ 2.0f16, got 0x{r_half:04x}"
    );
}

#[test]
fn tier3_audio_validation_and_metadata() {
    let tmp = tempfile::tempdir().unwrap();

    // Synthesize a valid 1-second 44100 Hz stereo 16-bit PCM WAV header + 100 frames
    let channels: u16 = 2;
    let sample_rate: u32 = 44_100;
    let bits_per_sample: u16 = 16;
    let frames: u32 = 4_410; // 0.1s
    let block_align = channels * (bits_per_sample / 8);
    let byte_rate = sample_rate * u32::from(block_align);
    let data_len = frames * u32::from(block_align);
    let riff_size = 36 + data_len;

    let mut wav = Vec::with_capacity((44 + data_len) as usize);
    wav.extend_from_slice(b"RIFF");
    wav.extend_from_slice(&riff_size.to_le_bytes());
    wav.extend_from_slice(b"WAVE");
    wav.extend_from_slice(b"fmt ");
    wav.extend_from_slice(&16u32.to_le_bytes());
    wav.extend_from_slice(&1u16.to_le_bytes()); // PCM
    wav.extend_from_slice(&channels.to_le_bytes());
    wav.extend_from_slice(&sample_rate.to_le_bytes());
    wav.extend_from_slice(&byte_rate.to_le_bytes());
    wav.extend_from_slice(&block_align.to_le_bytes());
    wav.extend_from_slice(&bits_per_sample.to_le_bytes());
    wav.extend_from_slice(b"data");
    wav.extend_from_slice(&data_len.to_le_bytes());
    wav.resize(wav.len() + data_len as usize, 0);

    let wav_path = tmp.path().join("beep.wav");
    fs::write(&wav_path, &wav).unwrap();

    let out = cook_audio(&wav_path).unwrap();
    assert_eq!(out.bytes.len(), wav.len());
    assert_eq!(out.metadata.format, "wav");
    assert_eq!(out.metadata.channels, 2);
    assert_eq!(out.metadata.sample_rate, 44_100);
    assert_eq!(out.metadata.frame_count, 4_410);
    assert!((out.metadata.duration_secs - 0.1).abs() < 1e-6);

    // Corrupt WAV must be rejected cleanly
    let bad_wav = tmp.path().join("bad.wav");
    fs::write(&bad_wav, b"NOT_A_WAV_FILE").unwrap();
    assert!(matches!(
        cook_audio(&bad_wav),
        Err(CookError::AudioInvalid { .. })
    ));

    // Synthesize valid FLAC header (STREAMINFO: 48000 Hz, 2 ch, 16-bit, 96000 frames = 2.0s)
    let mut flac = vec![0u8; 42];
    flac[0..4].copy_from_slice(b"fLaC");
    flac[4] = 0x80; // last metadata block, type 0 (STREAMINFO)
    flac[5..8].copy_from_slice(&[0, 0, 34]); // length 34
    // STREAMINFO offset = 8, bytes 10..18 -> file bytes 18..26
    // sample_rate = 48000 (0x0BB80) in top 20 bits; channels-1 = 1 (001) in next 3 bits; bps-1 = 15 (01111) in next 5 bits; total_samples = 96000 (0x17700) in low 36 bits
    let sr = 48_000u32;
    let ch_m1 = 1u32;
    let bps_m1 = 15u32;
    let total = 96_000u64;
    flac[18] = (sr >> 12) as u8;
    flac[19] = (sr >> 4) as u8;
    flac[20] = (((sr & 0x0F) << 4) | (ch_m1 << 1) | (bps_m1 >> 4)) as u8;
    flac[21] = (((bps_m1 & 0x0F) << 4) | ((total >> 32) as u32 & 0x0F)) as u8;
    flac[22..26].copy_from_slice(&(total as u32).to_be_bytes());
    let flac_path = tmp.path().join("tone.flac");
    fs::write(&flac_path, &flac).unwrap();
    let flac_out = cook_audio(&flac_path).unwrap();
    assert_eq!(flac_out.metadata.format, "flac");
    assert_eq!(flac_out.metadata.sample_rate, 48_000);
    assert_eq!(flac_out.metadata.channels, 2);
    assert_eq!(flac_out.metadata.frame_count, 96_000);
    assert!((flac_out.metadata.duration_secs - 2.0).abs() < 1e-6);

    // Synthesize valid Ogg Vorbis page
    let mut ogg = vec![0u8; 28 + 30];
    ogg[0..4].copy_from_slice(b"OggS");
    ogg[6..14].copy_from_slice(&22_050u64.to_le_bytes()); // granule pos = 0.5s at 44100 Hz
    ogg[26] = 1; // 1 segment
    ogg[27] = 30;
    ogg[28..35].copy_from_slice(b"\x01vorbis");
    ogg[39] = 2; // 2 channels
    ogg[40..44].copy_from_slice(&44_100u32.to_le_bytes());
    let ogg_path = tmp.path().join("music.ogg");
    fs::write(&ogg_path, &ogg).unwrap();
    let ogg_out = cook_audio(&ogg_path).unwrap();
    assert_eq!(ogg_out.metadata.format, "ogg");
    assert_eq!(ogg_out.metadata.channels, 2);
    assert_eq!(ogg_out.metadata.sample_rate, 44_100);
    assert_eq!(ogg_out.metadata.frame_count, 22_050);

    // Synthesize valid MPEG1 Layer III MP3 frame header (128 kbps, 44100 Hz, stereo)
    let mut mp3 = vec![0u8; 417];
    mp3[0] = 0xFF;
    mp3[1] = 0xFB; // MPEG1 (11), Layer III (01), no CRC (1)
    mp3[2] = 0x90; // 128 kbps (1001), 44100 Hz (00)
    mp3[3] = 0x00; // Stereo (00)
    let mp3_path = tmp.path().join("sfx.mp3");
    fs::write(&mp3_path, &mp3).unwrap();
    let mp3_out = cook_audio(&mp3_path).unwrap();
    assert_eq!(mp3_out.metadata.format, "mp3");
    assert_eq!(mp3_out.metadata.channels, 2);
    assert_eq!(mp3_out.metadata.sample_rate, 44_100);
}

#[cfg(unix)]
#[test]
fn tier3_model_cook_invocation_and_mtl_invalidation() {
    use std::os::unix::fs::PermissionsExt;

    let tmp = tempfile::tempdir().unwrap();
    let proj = tmp.path().join("model_proj");
    fs::create_dir_all(proj.join("Content/Models")).unwrap();
    fs::write(
        proj.join("m.mproj"),
        "[project]\nformat = 2\n[project.props]\nname = \"Models\"\n",
    )
    .unwrap();
    fs::write(
        proj.join("Content/Models/tri.mtl"),
        "newmtl Mat\nKd 1 0 0\n",
    )
    .unwrap();
    fs::write(
        proj.join("Content/Models/tri.obj"),
        "mtllib tri.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n",
    )
    .unwrap();

    // Build a valid minimal MMDL FlatBuffer that our mock mercury_model_cook writes to --output
    let mut fbb = mercury_fbs::flatbuffers::FlatBufferBuilder::new();
    let model_root = mercury_fbs::CookedModel::create(
        &mut fbb,
        &mercury_fbs::CookedModelArgs {
            format_version: 1,
            ..Default::default()
        },
    );
    mercury_fbs::finish_cooked_model_buffer(&mut fbb, model_root);
    let mmdl_template = tmp.path().join("template.mmdl");
    fs::write(&mmdl_template, fbb.finished_data()).unwrap();

    // Create an executable shell script acting as mock mercury_model_cook
    let mock_bin = tmp.path().join("mock_model_cook.sh");
    let script = format!(
        "#!/bin/sh\nout=\"\"\nwhile [ $# -gt 0 ]; do\n  if [ \"$1\" = \"--output\" ]; then out=\"$2\"; shift 2; continue; fi\n  shift\ndone\ncp \"{}\" \"$out\"\n",
        mmdl_template.display()
    );
    fs::write(&mock_bin, script).unwrap();
    fs::set_permissions(&mock_bin, fs::Permissions::from_mode(0o755)).unwrap();

    let mut opts = CookOptions::new(&proj, TargetProfile::Desktop);
    opts.model_cook_bin = Some(mock_bin);

    let r1 = cook_project_dir(&opts).unwrap();
    assert_eq!(r1.cooked, 2); // m.mproj + tri.obj
    assert!(r1.cache_dir.join("Content/Models/tri.obj.mbin").is_file());

    // Unchanged -> 0 recooked
    let r2 = cook_project_dir(&opts).unwrap();
    assert_eq!(r2.cooked, 0);

    // Edit sibling tri.mtl -> MUST invalidate tri.obj!
    fs::write(
        proj.join("Content/Models/tri.mtl"),
        "newmtl Mat\nKd 0 1 0\n",
    )
    .unwrap();
    let r3 = cook_project_dir(&opts).unwrap();
    assert_eq!(r3.cooked, 1);
    assert_eq!(r3.cooked_paths, vec!["Content/Models/tri.obj.mbin"]);
}

#[test]
fn tier3_model_missing_cooker_returns_clear_error() {
    let tmp = tempfile::tempdir().unwrap();
    let obj = tmp.path().join("cube.obj");
    fs::write(&obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n").unwrap();
    let out = tmp.path().join("cube.obj.mbin");

    // Passing a non-existent override path + isolated lookup behavior
    let nonexistent = tmp.path().join("definitely_missing_model_cook_binary");
    // Only assert error when mercury_model_cook isn't on PATH either
    if mercury_cook::tier3::resolve_model_cook_bin(Some(&nonexistent)).is_none() {
        let err = cook_model(&obj, &out, "res://cube.obj", tmp.path(), Some(&nonexistent))
            .unwrap_err();
        assert!(matches!(err, CookError::ModelCookerUnavailable { .. }));
    }
}

// =========================================================================
// Incremental Cache, Prefab Invalidation, and --pack .mpk Tests
// =========================================================================

#[test]
fn incremental_cache_prefab_invalidation_and_pack() {
    let tmp = tempfile::tempdir().unwrap();
    let proj = tmp.path().join("proj");
    fs::create_dir_all(proj.join("Content/Maps")).unwrap();
    fs::create_dir_all(proj.join("Content/Prefabs")).unwrap();
    fs::create_dir_all(proj.join("Content/Assets")).unwrap();

    fs::write(
        proj.join("demo.mproj"),
        "[project]\nformat = 2\n[project.props]\nname = \"Demo\"\nmain_map = \"res://Content/Maps/main.mmap\"\n",
    )
    .unwrap();
    fs::write(
        proj.join("Content/Prefabs/Box.mprefab"),
        "[mprefab]\nformat = 2\n[[node]]\nname = \"Box\"\n[[component]]\nnode = \".\"\ntype = \"Transform\"\n[component.props]\nscale = { vec3 = [1.0, 1.0, 1.0] }\n",
    )
    .unwrap();
    fs::write(
        proj.join("Content/Maps/main.mmap"),
        "[mmap]\nformat = 2\n[[ext_resource]]\nid = \"1\"\npath = \"res://Content/Prefabs/Box.mprefab\"\ntype = \"Prefab\"\n[[node]]\nname = \"Root\"\n[[node]]\nname = \"Crate\"\nparent = \".\"\ninstance = { ext = \"1\" }\n",
    )
    .unwrap();
    fs::write(
        proj.join("Content/Assets/mat.masset"),
        "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\nroughness = 0.5\n",
    )
    .unwrap();

    let opts = CookOptions::new(&proj, TargetProfile::Desktop);
    let r1 = cook_project_dir(&opts).unwrap();
    assert_eq!(r1.total_assets, 4);
    assert_eq!(r1.cooked, 4);
    assert_eq!(r1.skipped, 0);

    // Second run with no changes -> 0 cooked, 4 skipped!
    let r2 = cook_project_dir(&opts).unwrap();
    assert_eq!(r2.cooked, 0);
    assert_eq!(r2.skipped, 4);

    // Edit Box.mprefab -> MUST invalidate BOTH Box.mprefab AND main.mmap (while demo.mproj & mat.masset stay skipped!)
    fs::write(
        proj.join("Content/Prefabs/Box.mprefab"),
        "[mprefab]\nformat = 2\n[[node]]\nname = \"Box\"\n[[component]]\nnode = \".\"\ntype = \"Transform\"\n[component.props]\nscale = { vec3 = [3.0, 3.0, 3.0] }\n",
    )
    .unwrap();

    let r3 = cook_project_dir(&opts).unwrap();
    assert_eq!(r3.cooked, 2);
    assert_eq!(r3.skipped, 2);
    assert!(r3.cooked_paths.contains(&"Content/Prefabs/Box.mprefab.mbin".to_owned()));
    assert!(r3.cooked_paths.contains(&"Content/Maps/main.mmap.mbin".to_owned()));

    // Verify cooked main.mmap picked up the new scale (3.0) from Box.mprefab!
    let map_bytes = fs::read(r3.cache_dir.join("Content/Maps/main.mmap.mbin")).unwrap();
    let cooked_map = root_as_cooked_map(&map_bytes).unwrap();
    let crate_node = cooked_map.nodes().unwrap().get(1);
    let scale_vec = crate_node
        .components()
        .unwrap()
        .get(0)
        .properties()
        .unwrap()
        .get(0)
        .value_as_vec_3_value()
        .unwrap()
        .v()
        .unwrap();
    assert_eq!(scale_vec.x(), 3.0);

    // Deleting mat.masset prunes it from manifest & removes stale .mbin
    fs::remove_file(proj.join("Content/Assets/mat.masset")).unwrap();
    let r4 = cook_project_dir(&opts).unwrap();
    assert_eq!(r4.cooked, 0);
    assert_eq!(r4.removed, 1);
    assert!(!r4.cache_dir.join("Content/Assets/mat.masset.mbin").exists());

    // Test --pack plain
    let pack_plain_dir = tmp.path().join("pack_plain");
    let plain_report =
        pack_cooked_dir(&r4.cache_dir, &pack_plain_dir, &PackCookedOptions::default()).unwrap();
    assert_eq!(plain_report.entry_count, 4); // 3 cooked assets + manifest.json
    let reader = PackReader::open(&pack_plain_dir.join("game.mpk")).unwrap();
    let packed_map = reader.read_by_path("Content/Maps/main.mmap.mbin").unwrap();
    assert_eq!(packed_map, map_bytes);

    // Test --pack with --strip-paths and --encrypt-key
    let key = parse_encrypt_key_hex(
        "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
    )
    .unwrap();
    let pack_sec_dir = tmp.path().join("pack_sec");
    let sec_opts = PackCookedOptions {
        strip_paths: true,
        encrypt_key: Some(key),
        ..Default::default()
    };
    let sec_report = pack_cooked_dir(&r4.cache_dir, &pack_sec_dir, &sec_opts).unwrap();
    assert_eq!(sec_report.entry_count, 3); // manifest.json omitted when strip_paths = true!

    // Confirm zero cleartext paths in .mindex
    let mindex_raw = fs::read(&sec_report.index_path).unwrap();
    assert!(!mindex_raw.windows(9).any(|w| w == b"main.mmap"));

    // Confirm wrong key fails and right key reads by hash
    assert!(PackReader::open_with_key(&pack_sec_dir.join("game.mpk"), Some([0xFF; 32])).is_err());
    let sec_reader =
        PackReader::open_with_key(&pack_sec_dir.join("game.mpk"), Some(key)).unwrap();
    let h = hash_path("Content/Maps/main.mmap.mbin");
    assert_eq!(sec_reader.read_by_hash(h).unwrap(), map_bytes);
}

#[test]
fn cli_binary_cook_and_pack_end_to_end() {
    let tmp = tempfile::tempdir().unwrap();
    let proj = tmp.path().join("cli_proj");
    fs::create_dir_all(proj.join("Content/Maps")).unwrap();
    fs::write(
        proj.join("cli.mproj"),
        "[project]\nformat = 2\n[project.props]\nname = \"CliDemo\"\n",
    )
    .unwrap();
    fs::write(
        proj.join("Content/Maps/main.mmap"),
        "[mmap]\nformat = 2\n[[node]]\nname = \"Root\"\n",
    )
    .unwrap();

    let pack_out = tmp.path().join("dist");
    let bin = env!("CARGO_BIN_EXE_mercury-cook");
    let status = Command::new(bin)
        .arg("--project")
        .arg(&proj)
        .arg("--profile")
        .arg("web")
        .arg("--pack")
        .arg(&pack_out)
        .arg("--strip-paths")
        .arg("--encrypt-key")
        .arg("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef")
        .arg("--quiet")
        .status()
        .unwrap();
    assert!(status.success(), "mercury-cook CLI failed");
    assert!(proj.join(".mercury/cooked/web/manifest.json").is_file());
    assert!(pack_out.join("game.mpk").is_file());
    assert!(pack_out.join("game.mindex").is_file());
}

// =========================================================================
// Integration Test: Cook ALL 6 Real `examples/` Projects
// =========================================================================

#[test]
fn integration_cook_all_six_real_example_projects() {
    let examples_dir = repo_root().join("examples");
    let projects = [
        "cpp_hello",
        "roll_a_ball",
        "pong",
        "breakout",
        "space_invaders",
        "monkey_ball",
    ];

    let tmp = tempfile::tempdir().unwrap();
    let mut grand_total_assets = 0usize;

    for proj_name in projects {
        let proj_dir = examples_dir.join(proj_name);
        assert!(
            proj_dir.is_dir(),
            "missing example project dir: {}",
            proj_dir.display()
        );
        let cache_dir = tmp.path().join(proj_name).join("desktop");

        let mut opts = CookOptions::new(&proj_dir, TargetProfile::Desktop);
        opts.cache_dir = Some(cache_dir.clone());
        opts.quiet = true;

        // Pass 1: Cold cook
        let report1 = cook_project_dir(&opts)
            .unwrap_or_else(|e| panic!("failed cooking example '{proj_name}': {e}"));
        assert!(
            report1.total_assets >= 2,
            "example '{proj_name}' should have >= 2 cookable assets"
        );
        assert_eq!(report1.cooked, report1.total_assets);
        assert_eq!(report1.skipped, 0);
        grand_total_assets += report1.total_assets;

        // Verify manifest.json loads cleanly and EVERY cooked file verifies via FlatBuffers / KTX2!
        let manifest = CookManifest::load(&cache_dir.join("manifest.json")).unwrap();
        assert_eq!(manifest.entries.len(), report1.total_assets);

        for entry in manifest.entries.values() {
            let cooked_file = cache_dir.join(&entry.cooked_path);
            let bytes = fs::read(&cooked_file).unwrap_or_else(|e| {
                panic!("missing cooked file {}: {e}", cooked_file.display())
            });
            assert_eq!(bytes.len() as u64, entry.cooked_size);

            match entry.kind {
                AssetKind::Project => {
                    assert!(cooked_project_buffer_has_identifier(&bytes));
                    let p = root_as_cooked_project(&bytes).unwrap();
                    assert!(p.name().is_some());
                }
                AssetKind::Map | AssetKind::Prefab => {
                    assert!(cooked_map_buffer_has_identifier(&bytes));
                    let m = root_as_cooked_map(&bytes).unwrap();
                    assert!(!m.nodes().unwrap().is_empty());
                }
                AssetKind::Asset => {
                    assert!(cooked_asset_buffer_has_identifier(&bytes));
                    let a = root_as_cooked_asset(&bytes).unwrap();
                    assert!(a.type_name().is_some());
                }
                AssetKind::Animator => {
                    assert!(cooked_animator_controller_buffer_has_identifier(&bytes));
                    root_as_cooked_animator_controller(&bytes).unwrap();
                }
                AssetKind::InputActions => {
                    assert!(cooked_input_actions_buffer_has_identifier(&bytes));
                    let inp = root_as_cooked_input_actions(&bytes).unwrap();
                    assert!(!inp.actions().unwrap().is_empty());
                }
                AssetKind::Uxml => {
                    assert!(cooked_visual_tree_buffer_has_identifier(&bytes));
                    let tree = root_as_cooked_visual_tree(&bytes).unwrap();
                    assert!(!tree.nodes().unwrap().is_empty());
                }
                AssetKind::Uss => {
                    assert!(cooked_style_sheet_buffer_has_identifier(&bytes));
                    let sheet = root_as_cooked_style_sheet(&bytes).unwrap();
                    assert!(!sheet.rules().unwrap().is_empty());
                }
                AssetKind::Texture => {
                    let ktx = parse_ktx2(&bytes).unwrap();
                    assert!(ktx.width >= 1 && ktx.height >= 1);
                    assert!(ktx.level_count >= 1);
                    // Decompress mip 0 to verify valid Zstd payload
                    let l0 = ktx.levels[0];
                    let slice =
                        &bytes[l0.byte_offset as usize..(l0.byte_offset + l0.byte_length) as usize];
                    let decoded =
                        zstd::bulk::decompress(slice, l0.uncompressed_byte_length as usize)
                            .unwrap();
                    assert_eq!(decoded.len() as u64, u64::from(ktx.width) * u64::from(ktx.height) * 4);
                }
                AssetKind::Audio | AssetKind::Model | AssetKind::Font | AssetKind::Svg => {}
            }
        }

        // Pass 2: Incremental cook MUST skip 100% of files (0 recooked!)
        let report2 = cook_project_dir(&opts).unwrap();
        assert_eq!(
            report2.cooked, 0,
            "second incremental cook of '{proj_name}' must recook 0 files"
        );
        assert_eq!(report2.skipped, report1.total_assets);
    }

    assert!(
        grand_total_assets >= 40,
        "expected >= 40 total cooked assets across all 6 examples, got {grand_total_assets}"
    );
}

fn make_test_png(w: u32, h: u32) -> Vec<u8> {
    let img = image::RgbaImage::from_fn(w, h, |x, y| {
        image::Rgba([(x * 32) as u8, (y * 32) as u8, 128, 255])
    });
    let mut png_bytes = Vec::new();
    let mut cursor = std::io::Cursor::new(&mut png_bytes);
    image::DynamicImage::ImageRgba8(img)
        .write_to(&mut cursor, image::ImageFormat::Png)
        .unwrap();
    png_bytes
}

#[test]
fn cook_respects_gitignore_skips_builds_and_cooks_root_textures() {
    let tmp = tempfile::tempdir().unwrap();
    let proj = tmp.path().join("proj");
    fs::create_dir_all(proj.join("textures/prototype")).unwrap();
    fs::create_dir_all(proj.join("Content/Textures")).unwrap();
    fs::create_dir_all(proj.join("Content/Assets")).unwrap();
    fs::create_dir_all(proj.join("private/raw_pack")).unwrap();
    fs::create_dir_all(proj.join("Builds/macos")).unwrap();

    fs::write(
        proj.join("demo.mproj"),
        "[project]\nformat = 2\n[project.props]\nname = \"IgnoreDemo\"\n",
    )
    .unwrap();
    fs::write(proj.join(".gitignore"), ".mercury/\nprivate/\nBuilds/\n").unwrap();

    // Corrupt files in ignored dirs MUST be skipped without failing cook!
    fs::write(proj.join("private/raw_pack/broken.png"), b"not a png").unwrap();
    fs::write(proj.join("Builds/macos/junk.png"), b"not a png").unwrap();

    let png = make_test_png(4, 4);
    fs::write(proj.join("textures/prototype/dark_grid.png"), &png).unwrap();
    fs::write(proj.join("Content/Textures/wall.png"), &png).unwrap();
    fs::write(
        proj.join("Content/Assets/floor.masset"),
        "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\ntexture = { res = \"res://textures/prototype/dark_grid.png\" }\n",
    )
    .unwrap();

    let opts = CookOptions::new(&proj, TargetProfile::Desktop);
    let report = cook_project_dir(&opts).unwrap();
    assert_eq!(report.total_assets, 4); // mproj + 2 textures + 1 masset
    assert_eq!(report.cooked, 4);
    assert!(report.failed_assets.is_empty());
    assert!(report.cache_dir.join("textures/prototype/dark_grid.png.ktx2").is_file());
    assert!(report.cache_dir.join("Content/Textures/wall.png.ktx2").is_file());
    assert!(!report.cache_dir.join("private").exists());
    assert!(!report.cache_dir.join("Builds").exists());
}

#[test]
fn cook_continue_on_error_still_cooks_valid_textures_and_writes_manifest() {
    let tmp = tempfile::tempdir().unwrap();
    let proj = tmp.path().join("proj");
    fs::create_dir_all(proj.join("textures")).unwrap();
    fs::write(
        proj.join("demo.mproj"),
        "[project]\nformat = 2\n[project.props]\nname = \"ResilientDemo\"\n",
    )
    .unwrap();
    fs::write(proj.join("textures/a_corrupt.png"), b"corrupt image bytes").unwrap();
    fs::write(proj.join("textures/z_valid.png"), make_test_png(4, 4)).unwrap();

    let mut opts = CookOptions::new(&proj, TargetProfile::Desktop);
    opts.continue_on_error = true;
    let report = cook_project_dir(&opts).unwrap();
    assert_eq!(report.cooked, 2); // demo.mproj + z_valid.png
    assert_eq!(report.failed_assets.len(), 1);
    assert_eq!(report.failed_assets[0].0, "res://textures/a_corrupt.png");
    assert!(report.cache_dir.join("textures/z_valid.png.ktx2").is_file());
    assert!(report.cache_dir.join("manifest.json").is_file());
}

#[test]
fn ensure_cooked_assets_for_res_paths_cooks_material_and_transitive_texture() {
    let tmp = tempfile::tempdir().unwrap();
    let proj = tmp.path().join("proj");
    fs::create_dir_all(proj.join("textures/prototype")).unwrap();
    fs::create_dir_all(proj.join("Content/Assets")).unwrap();

    fs::write(proj.join("textures/prototype/dark_grid.png"), make_test_png(4, 4)).unwrap();
    fs::write(
        proj.join("Content/Assets/proto_floor.masset"),
        "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\ntexture = { res = \"res://textures/prototype/dark_grid.png\" }\n",
    )
    .unwrap();

    let cooked = mercury_cook::ensure_cooked_assets_for_res_paths(
        &proj,
        TargetProfile::Desktop,
        &["res://Content/Assets/proto_floor.masset".to_owned()],
    );
    assert_eq!(cooked.len(), 2);
    assert!(
        proj.join(".mercury/cooked/desktop/Content/Assets/proto_floor.masset.mbin")
            .is_file()
    );
    assert!(
        proj.join(".mercury/cooked/desktop/textures/prototype/dark_grid.png.ktx2")
            .is_file()
    );

    // Calling again immediately when fresh cooks 0 files
    let cooked_again = mercury_cook::ensure_cooked_assets_for_res_paths(
        &proj,
        TargetProfile::Desktop,
        &["res://Content/Assets/proto_floor.masset".to_owned()],
    );
    assert!(cooked_again.is_empty());
}

#[test]
fn cook_material_preserves_texture_filter_and_model_verifies_nearest_filter() {
    let masset = r#"
[masset]
format = 2
type = "Material"
[masset.props]
texture = { res = "res://Sprites/hero.png" }
texture_filter = "nearest"
unlit = true
"#;
    let cooked = cook_asset(
        masset,
        "res://Assets/pixel_sprite.masset",
        Path::new("pixel_sprite.masset"),
    )
    .expect("cook nearest Material asset");
    assert!(cooked_asset_buffer_has_identifier(&cooked.bytes));
    let asset = root_as_cooked_asset(&cooked.bytes).expect("valid CookedAsset");
    let props = asset.properties().expect("Material properties");
    let filter_prop = (0..props.len())
        .map(|i| props.get(i))
        .find(|p| p.key() == Some("texture_filter"))
        .expect("texture_filter property cooked");
    assert_eq!(
        filter_prop
            .value_as_string_value()
            .and_then(|s| s.v()),
        Some("nearest")
    );

    // Also verify a CookedModel whose material specifies TextureFilterMode::Nearest
    // round-trips cleanly through mercury_fbs verification.
    let mut fbb = mercury_fbs::flatbuffers::FlatBufferBuilder::new();
    let mat_name = fbb.create_string("PixelMat");
    let mat = mercury_fbs::CookedModelMaterial::create(
        &mut fbb,
        &mercury_fbs::CookedModelMaterialArgs {
            name: Some(mat_name),
            texture_filter: mercury_fbs::TextureFilterMode::Nearest,
            ..Default::default()
        },
    );
    let mats = fbb.create_vector(&[mat]);
    let model = mercury_fbs::CookedModel::create(
        &mut fbb,
        &mercury_fbs::CookedModelArgs {
            format_version: 1,
            materials: Some(mats),
            ..Default::default()
        },
    );
    mercury_fbs::finish_cooked_model_buffer(&mut fbb, model);
    let mmdl = fbb.finished_data();
    assert!(mercury_fbs::cooked_model_buffer_has_identifier(mmdl));
    let parsed = mercury_fbs::root_as_cooked_model(mmdl).expect("valid MMDL");
    assert_eq!(
        parsed.materials().unwrap().get(0).texture_filter(),
        mercury_fbs::TextureFilterMode::Nearest
    );
}
