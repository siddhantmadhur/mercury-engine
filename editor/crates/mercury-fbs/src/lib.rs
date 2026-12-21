// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Generated FlatBuffers bindings for Mercury Engine's cooked binary assets.
//!
//! Regenerated from `schemas/*.fbs` by `scripts/gen_fbs.sh`.

#![allow(clippy::all)]

#[allow(
    dead_code,
    unused_imports,
    non_camel_case_types,
    non_snake_case,
    non_upper_case_globals,
    clippy::all,
    mismatched_lifetime_syntaxes
)]
#[path = "generated/mod.rs"]
pub mod generated;

pub use flatbuffers;
pub use generated::mercury::fbs::*;

/// Standard 64-bit FNV-1a path hash matching `Mercury::mpack::HashPath`.
#[inline]
pub fn fnv1a_64(bytes: &[u8]) -> u64 {
    let mut hash: u64 = 0xcbf29ce484222325;
    for &b in bytes {
        hash ^= u64::from(b);
        hash = hash.wrapping_mul(0x100000001b3);
    }
    hash
}

#[cfg(test)]
mod tests {
    use super::*;
    use flatbuffers::FlatBufferBuilder;

    fn make_ref<'a>(
        fbb: &mut FlatBufferBuilder<'a>,
        path: &str,
    ) -> flatbuffers::WIPOffset<ResourceRef<'a>> {
        let debug_path = fbb.create_string(path);
        ResourceRef::create(
            fbb,
            &ResourceRefArgs {
                path_hash: fnv1a_64(path.as_bytes()),
                debug_path: Some(debug_path),
            },
        )
    }

    #[test]
    fn roundtrip_cooked_project() {
        let mut fbb = FlatBufferBuilder::new();
        let name = fbb.create_string("RollABall");
        let version = fbb.create_string("1.0.0");
        let main_map = make_ref(&mut fbb, "res://maps/main.mmap");
        let input_actions = make_ref(&mut fbb, "res://input/game.minput");
        let win_title = fbb.create_string("Roll A Ball");
        let window = CookedWindowSettings::create(
            &mut fbb,
            &CookedWindowSettingsArgs {
                title: Some(win_title),
                width: 1920,
                height: 1080,
            },
        );
        let gravity = Vec3::new(0.0, -9.81, 0.0);
        let physics = CookedPhysicsSettings::create(
            &mut fbb,
            &CookedPhysicsSettingsArgs {
                gravity: Some(&gravity),
                tick_rate: 60,
                queries_hit_triggers: true,
            },
        );
        let render = CookedRenderSettings::create(
            &mut fbb,
            &CookedRenderSettingsArgs {
                pipeline: RenderPipeline::ForwardPlus,
                anti_aliasing: AntiAliasingMode::Taa,
                fsr: true,
                fsr_quality: FsrQuality::Ultra,
                render_scale: 0.75,
                fsr_sharpness: 0.9,
                gi_enabled: true,
                ..Default::default()
            },
        );
        let layer_default = fbb.create_string("Default");
        let layers = fbb.create_vector(&[layer_default]);
        let tag_player = fbb.create_string("Player");
        let tags = fbb.create_vector(&[tag_player]);

        let proj = CookedProject::create(
            &mut fbb,
            &CookedProjectArgs {
                format_version: 2,
                layout_version: 2,
                name: Some(name),
                version: Some(version),
                main_map: Some(main_map),
                window: Some(window),
                render: Some(render),
                physics: Some(physics),
                input_actions: Some(input_actions),
                layers: Some(layers),
                tags: Some(tags),
                ..Default::default()
            },
        );
        finish_cooked_project_buffer(&mut fbb, proj);
        let buf = fbb.finished_data();

        assert!(cooked_project_buffer_has_identifier(buf));
        let root = root_as_cooked_project(buf).expect("valid CookedProject");
        assert_eq!(root.name(), Some("RollABall"));
        assert_eq!(
            root.main_map().and_then(|r| r.debug_path()),
            Some("res://maps/main.mmap")
        );
        assert_eq!(root.window().unwrap().width(), 1920);
        assert_eq!(root.render().unwrap().pipeline(), RenderPipeline::ForwardPlus);
        assert_eq!(root.physics().unwrap().tick_rate(), 60);
        assert_eq!(root.layers().unwrap().get(0), "Default");
    }

    #[test]
    fn roundtrip_cooked_map_and_variants() {
        let mut fbb = FlatBufferBuilder::new();
        let pos_val = Vec3Value::create(
            &mut fbb,
            &Vec3ValueArgs {
                v: Some(&Vec3::new(1.0, 2.0, 3.0)),
            },
        );
        let pos_key = fbb.create_string("position");
        let prop_pos = PropertyEntry::create(
            &mut fbb,
            &PropertyEntryArgs {
                key: Some(pos_key),
                value_type: VariantValue::Vec3Value,
                value: Some(pos_val.as_union_value()),
            },
        );
        let int_item = IntValue::create(&mut fbb, &IntValueArgs { v: 42 });
        let boxed = VariantBox::create(
            &mut fbb,
            &VariantBoxArgs {
                value_type: VariantValue::IntValue,
                value: Some(int_item.as_union_value()),
            },
        );
        let arr_items = fbb.create_vector(&[boxed]);
        let arr_val = ArrayValue::create(
            &mut fbb,
            &ArrayValueArgs {
                items: Some(arr_items),
            },
        );
        let arr_key = fbb.create_string("scores");
        let prop_arr = PropertyEntry::create(
            &mut fbb,
            &PropertyEntryArgs {
                key: Some(arr_key),
                value_type: VariantValue::ArrayValue,
                value: Some(arr_val.as_union_value()),
            },
        );

        let comp_type = fbb.create_string("Transform");
        let props = fbb.create_vector(&[prop_pos, prop_arr]);
        let comp = CookedComponent::create(
            &mut fbb,
            &CookedComponentArgs {
                type_name: Some(comp_type),
                type_hash: fnv1a_64(b"Transform"),
                properties: Some(props),
            },
        );
        let comps = fbb.create_vector(&[comp]);
        let root_name = fbb.create_string("Root");
        let child_name = fbb.create_string("Ball");
        let tag = fbb.create_string("Player");
        let node0 = CookedNode::create(
            &mut fbb,
            &CookedNodeArgs {
                parent_idx: -1,
                uid: 1,
                name: Some(root_name),
                active: true,
                ..Default::default()
            },
        );
        let node1 = CookedNode::create(
            &mut fbb,
            &CookedNodeArgs {
                parent_idx: 0,
                uid: 2,
                name: Some(child_name),
                tag: Some(tag),
                layer: 3,
                active: true,
                components: Some(comps),
                ..Default::default()
            },
        );
        let nodes = fbb.create_vector(&[node0, node1]);
        let map = CookedMap::create(
            &mut fbb,
            &CookedMapArgs {
                format_version: 2,
                is_prefab: false,
                nodes: Some(nodes),
                ..Default::default()
            },
        );
        finish_cooked_map_buffer(&mut fbb, map);
        let buf = fbb.finished_data();

        assert!(cooked_map_buffer_has_identifier(buf));
        let root = root_as_cooked_map(buf).expect("valid CookedMap");
        let ns = root.nodes().unwrap();
        assert_eq!(ns.len(), 2);
        assert_eq!(ns.get(0).parent_idx(), -1);
        assert_eq!(ns.get(1).parent_idx(), 0);
        assert_eq!(ns.get(1).tag(), Some("Player"));
        let c0 = ns.get(1).components().unwrap().get(0);
        assert_eq!(c0.type_name(), Some("Transform"));
        let p0 = c0.properties().unwrap().get(0);
        assert_eq!(p0.value_as_vec_3_value().unwrap().v().unwrap().y(), 2.0);
        let p1 = c0.properties().unwrap().get(1);
        assert_eq!(
            p1.value_as_array_value()
                .unwrap()
                .items()
                .unwrap()
                .get(0)
                .value_as_int_value()
                .unwrap()
                .v(),
            42
        );
    }

    #[test]
    fn roundtrip_cooked_asset() {
        let mut fbb = FlatBufferBuilder::new();
        let ty = fbb.create_string("Material");
        let res = make_ref(&mut fbb, "res://assets/white.masset");
        let col_val = ColorValue::create(
            &mut fbb,
            &ColorValueArgs {
                v: Some(&Color::new(1.0, 0.5, 0.25, 1.0)),
            },
        );
        let key = fbb.create_string("color");
        let prop = PropertyEntry::create(
            &mut fbb,
            &PropertyEntryArgs {
                key: Some(key),
                value_type: VariantValue::ColorValue,
                value: Some(col_val.as_union_value()),
            },
        );
        let props = fbb.create_vector(&[prop]);
        let asset = CookedAsset::create(
            &mut fbb,
            &CookedAssetArgs {
                format_version: 2,
                type_name: Some(ty),
                type_hash: fnv1a_64(b"Material"),
                resource: Some(res),
                properties: Some(props),
                ..Default::default()
            },
        );
        finish_cooked_asset_buffer(&mut fbb, asset);
        let buf = fbb.finished_data();

        assert!(cooked_asset_buffer_has_identifier(buf));
        let root = root_as_cooked_asset(buf).expect("valid CookedAsset");
        assert_eq!(root.type_name(), Some("Material"));
        assert_eq!(
            root.properties()
                .unwrap()
                .get(0)
                .value_as_color_value()
                .unwrap()
                .v()
                .unwrap()
                .g(),
            0.5
        );
    }

    #[test]
    fn roundtrip_cooked_animator() {
        let mut fbb = FlatBufferBuilder::new();
        let model = make_ref(&mut fbb, "res://characters/hero.fbx");
        let root_node = fbb.create_string("root");
        let pname = fbb.create_string("Speed");
        let param = CookedAnimatorParameter::create(
            &mut fbb,
            &CookedAnimatorParameterArgs {
                name: Some(pname),
                param_type: AnimatorParamType::Float,
                default_value: 0.0,
            },
        );
        let params = fbb.create_vector(&[param]);

        let clip_name = fbb.create_string("Idle");
        let state_name = fbb.create_string("Idle");
        let state = CookedAnimatorState::create(
            &mut fbb,
            &CookedAnimatorStateArgs {
                name: Some(state_name),
                speed: 1.0,
                blend: AnimatorBlendType::Clip,
                clip: Some(clip_name),
                ..Default::default()
            },
        );
        let states = fbb.create_vector(&[state]);
        let cond_param = fbb.create_string("Speed");
        let cond = CookedAnimatorCondition::create(
            &mut fbb,
            &CookedAnimatorConditionArgs {
                parameter: Some(cond_param),
                parameter_idx: 0,
                mode: AnimatorConditionMode::Greater,
                threshold: 0.1,
            },
        );
        let conds = fbb.create_vector(&[cond]);
        let trans = CookedAnimatorTransition::create(
            &mut fbb,
            &CookedAnimatorTransitionArgs {
                from_state: -1,
                to_state: 0,
                duration: 0.25,
                fixed_duration: true,
                conditions: Some(conds),
                ..Default::default()
            },
        );
        let transitions = fbb.create_vector(&[trans]);
        let lname = fbb.create_string("Base");
        let layer = CookedAnimatorLayer::create(
            &mut fbb,
            &CookedAnimatorLayerArgs {
                name: Some(lname),
                weight: 1.0,
                states: Some(states),
                default_state: 0,
                transitions: Some(transitions),
                ..Default::default()
            },
        );
        let layers = fbb.create_vector(&[layer]);
        let ctrl = CookedAnimatorController::create(
            &mut fbb,
            &CookedAnimatorControllerArgs {
                format_version: 2,
                model: Some(model),
                loop_all: true,
                root_motion_node: Some(root_node),
                parameters: Some(params),
                layers: Some(layers),
                ..Default::default()
            },
        );
        finish_cooked_animator_controller_buffer(&mut fbb, ctrl);
        let buf = fbb.finished_data();

        assert!(cooked_animator_controller_buffer_has_identifier(buf));
        let root = root_as_cooked_animator_controller(buf).expect("valid CookedAnimatorController");
        assert_eq!(root.root_motion_node(), Some("root"));
        assert_eq!(root.layers().unwrap().get(0).name(), Some("Base"));
        assert_eq!(
            root.layers()
                .unwrap()
                .get(0)
                .transitions()
                .unwrap()
                .get(0)
                .conditions()
                .unwrap()
                .get(0)
                .mode(),
            AnimatorConditionMode::Greater
        );
    }

    #[test]
    fn roundtrip_cooked_input_actions() {
        let mut fbb = FlatBufferBuilder::new();
        let map_name = fbb.create_string("Player");
        let maps = fbb.create_vector(&[map_name]);
        let act_map = fbb.create_string("Player");
        let act_name = fbb.create_string("Move");
        let up_k = fbb.create_string("<Keyboard>/w");
        let down_k = fbb.create_string("<Keyboard>/s");
        let left_k = fbb.create_string("<Keyboard>/a");
        let right_k = fbb.create_string("<Keyboard>/d");
        let up = fbb.create_vector(&[up_k]);
        let down = fbb.create_vector(&[down_k]);
        let left = fbb.create_vector(&[left_k]);
        let right = fbb.create_vector(&[right_k]);
        let comp = CookedComposite2D::create(
            &mut fbb,
            &CookedComposite2DArgs {
                up: Some(up),
                down: Some(down),
                left: Some(left),
                right: Some(right),
            },
        );
        let composites = fbb.create_vector(&[comp]);
        let binding = fbb.create_string("<Gamepad>/leftStick");
        let bindings = fbb.create_vector(&[binding]);
        let action = CookedInputAction::create(
            &mut fbb,
            &CookedInputActionArgs {
                map_name: Some(act_map),
                name: Some(act_name),
                action_type: InputActionType::Value,
                vector2: true,
                bindings: Some(bindings),
                composites: Some(composites),
            },
        );
        let actions = fbb.create_vector(&[action]);
        let doc = CookedInputActions::create(
            &mut fbb,
            &CookedInputActionsArgs {
                format_version: 2,
                maps: Some(maps),
                actions: Some(actions),
                ..Default::default()
            },
        );
        finish_cooked_input_actions_buffer(&mut fbb, doc);
        let buf = fbb.finished_data();

        assert!(cooked_input_actions_buffer_has_identifier(buf));
        let root = root_as_cooked_input_actions(buf).expect("valid CookedInputActions");
        assert_eq!(root.maps().unwrap().get(0), "Player");
        let a0 = root.actions().unwrap().get(0);
        assert!(a0.vector2());
        assert_eq!(a0.action_type(), InputActionType::Value);
        assert_eq!(
            a0.composites().unwrap().get(0).up().unwrap().get(0),
            "<Keyboard>/w"
        );
    }

    #[test]
    fn roundtrip_cooked_ui_uxml_and_uss() {
        // 1. CookedVisualTree ("MUIX")
        let mut fbb = FlatBufferBuilder::new();
        let src = make_ref(&mut fbb, "res://ui/hud.uxml");
        let sheet = make_ref(&mut fbb, "res://ui/hud.uss");
        let sheets = fbb.create_vector(&[sheet]);
        let root_type = fbb.create_string("UXML");
        let label_type = fbb.create_string("Label");
        let attr_n = fbb.create_string("text");
        let attr_v = fbb.create_string("Score: 0");
        let attr = CookedUxmlAttribute::create(
            &mut fbb,
            &CookedUxmlAttributeArgs {
                name: Some(attr_n),
                value: Some(attr_v),
            },
        );
        let attrs = fbb.create_vector(&[attr]);
        let n0 = CookedUxmlNode::create(
            &mut fbb,
            &CookedUxmlNodeArgs {
                parent_idx: -1,
                type_name: Some(root_type),
                style_sheets: Some(sheets),
                ..Default::default()
            },
        );
        let n1 = CookedUxmlNode::create(
            &mut fbb,
            &CookedUxmlNodeArgs {
                parent_idx: 0,
                type_name: Some(label_type),
                attributes: Some(attrs),
                ..Default::default()
            },
        );
        let nodes = fbb.create_vector(&[n0, n1]);
        let tree = CookedVisualTree::create(
            &mut fbb,
            &CookedVisualTreeArgs {
                format_version: 1,
                source: Some(src),
                nodes: Some(nodes),
                ..Default::default()
            },
        );
        finish_cooked_visual_tree_buffer(&mut fbb, tree);
        let uxml_buf = fbb.finished_data().to_vec();
        assert!(cooked_visual_tree_buffer_has_identifier(&uxml_buf));
        let parsed_tree = root_as_cooked_visual_tree(&uxml_buf).expect("valid CookedVisualTree");
        assert_eq!(parsed_tree.nodes().unwrap().len(), 2);
        assert_eq!(parsed_tree.nodes().unwrap().get(1).type_name(), Some("Label"));

        // 2. CookedStyleSheet ("MUSS")
        let mut fbb2 = FlatBufferBuilder::new();
        let uss_src = make_ref(&mut fbb2, "res://ui/hud.uss");
        let cls = fbb2.create_string("hud-label");
        let classes = fbb2.create_vector(&[cls]);
        let part = CookedSimpleSelector::create(
            &mut fbb2,
            &CookedSimpleSelectorArgs {
                classes: Some(classes),
                pseudo: 1, // kPseudoHover
                ..Default::default()
            },
        );
        let parts = fbb2.create_vector(&[part]);
        let sel = CookedComplexSelector::create(
            &mut fbb2,
            &CookedComplexSelectorArgs {
                parts: Some(parts),
                specificity: 20,
                ..Default::default()
            },
        );
        let sels = fbb2.create_vector(&[sel]);
        let len_val = StyleLengthValue::create(
            &mut fbb2,
            &StyleLengthValueArgs {
                v: Some(&StyleLength::new(40.0, LengthUnit::Pixel)),
            },
        );
        let decl = CookedTypedDeclaration::create(
            &mut fbb2,
            &CookedTypedDeclarationArgs {
                property_id: StylePropertyId::Height,
                value_type: StyleValue::StyleLengthValue,
                value: Some(len_val.as_union_value()),
            },
        );
        let decls = fbb2.create_vector(&[decl]);
        let rule = CookedStyleRule::create(
            &mut fbb2,
            &CookedStyleRuleArgs {
                selectors: Some(sels),
                declarations: Some(decls),
                line: 3,
                ..Default::default()
            },
        );
        let rules = fbb2.create_vector(&[rule]);
        let sheet_tbl = CookedStyleSheet::create(
            &mut fbb2,
            &CookedStyleSheetArgs {
                format_version: 1,
                source: Some(uss_src),
                rules: Some(rules),
                ..Default::default()
            },
        );
        finish_cooked_style_sheet_buffer(&mut fbb2, sheet_tbl);
        let uss_buf = fbb2.finished_data();

        assert!(cooked_style_sheet_buffer_has_identifier(uss_buf));
        let parsed_sheet = root_as_cooked_style_sheet(uss_buf).expect("valid CookedStyleSheet");
        let r0 = parsed_sheet.rules().unwrap().get(0);
        assert_eq!(r0.selectors().unwrap().get(0).specificity(), 20);
        let d0 = r0.declarations().unwrap().get(0);
        assert_eq!(d0.property_id(), StylePropertyId::Height);
        assert_eq!(
            d0.value_as_style_length_value().unwrap().v().unwrap().value(),
            40.0
        );
    }

    #[test]
    fn roundtrip_cooked_model() {
        let mut fbb = FlatBufferBuilder::new();
        let src = make_ref(&mut fbb, "res://models/cube.glb");
        let node_name = fbb.create_string("Cube");
        let node_meshes = fbb.create_vector(&[0i32]);
        let node = CookedModelNode::create(
            &mut fbb,
            &CookedModelNodeArgs {
                name: Some(node_name),
                parent: -1,
                meshes: Some(node_meshes),
                position: Some(&Vec3::new(0.0, 0.0, 0.0)),
                rotation: Some(&Quat::new(0.0, 0.0, 0.0, 1.0)),
                scale: Some(&Vec3::new(1.0, 1.0, 1.0)),
                ..Default::default()
            },
        );
        let nodes = fbb.create_vector(&[node]);
        let mat_name = fbb.create_string("DefaultMat");
        let mat = CookedModelMaterial::create(
            &mut fbb,
            &CookedModelMaterialArgs {
                name: Some(mat_name),
                color: Some(&Color::new(1.0, 1.0, 1.0, 1.0)),
                metallic: 0.2,
                smoothness: 0.8,
                ..Default::default()
            },
        );
        let mats = fbb.create_vector(&[mat]);
        let mesh_name = fbb.create_string("CubeMesh");
        let cluster = CookedMeshCluster::new(
            0,
            3,
            &Vec3::new(-1.0, -1.0, -1.0),
            &Vec3::new(1.0, 1.0, 1.0),
        );
        let clusters = fbb.create_vector(&[cluster]);
        let bone = CookedModelBone::new(
            0,
            &Mat4::new(&[
                1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0,
            ]),
        );
        let bones = fbb.create_vector(&[bone]);
        let mesh = CookedModelMesh::create(
            &mut fbb,
            &CookedModelMeshArgs {
                name: Some(mesh_name),
                node: 0,
                material: 0,
                vertex_format: VertexFormat::ModelVertex96,
                vertex_stride: 96,
                vertex_offset: 0,
                vertex_count: 3,
                index_format: IndexFormat::Uint32,
                index_offset: 0,
                index_count: 3,
                bounds_min: Some(&Vec3::new(-1.0, -1.0, -1.0)),
                bounds_max: Some(&Vec3::new(1.0, 1.0, 1.0)),
                skinned: true,
                clusters: Some(clusters),
                bones: Some(bones),
            },
        );
        let meshes = fbb.create_vector(&[mesh]);
        let vblob = fbb.create_vector(&vec![0u8; 96 * 3]);
        let iblob = fbb.create_vector(&[0u8, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0]);
        let model = CookedModel::create(
            &mut fbb,
            &CookedModelArgs {
                format_version: 1,
                source: Some(src),
                bounds_min: Some(&Vec3::new(-1.0, -1.0, -1.0)),
                bounds_max: Some(&Vec3::new(1.0, 1.0, 1.0)),
                nodes: Some(nodes),
                materials: Some(mats),
                meshes: Some(meshes),
                vertex_blob: Some(vblob),
                index_blob: Some(iblob),
                ..Default::default()
            },
        );
        finish_cooked_model_buffer(&mut fbb, model);
        let buf = fbb.finished_data();

        assert!(cooked_model_buffer_has_identifier(buf));
        let root = root_as_cooked_model(buf).expect("valid CookedModel");
        assert_eq!(root.meshes().unwrap().get(0).vertex_count(), 3);
        assert_eq!(root.vertex_blob().unwrap().len(), 96 * 3);
        assert_eq!(root.meshes().unwrap().get(0).bones().unwrap().get(0).node(), 0);
        assert_eq!(
            root.materials().unwrap().get(0).texture_filter(),
            TextureFilterMode::Linear
        );
    }

    #[test]
    fn roundtrip_cooked_model_texture_filter_mode() {
        let mut fbb = FlatBufferBuilder::new();
        let linear_name = fbb.create_string("LinearMat");
        let linear_mat = CookedModelMaterial::create(
            &mut fbb,
            &CookedModelMaterialArgs {
                name: Some(linear_name),
                ..Default::default()
            },
        );
        let nearest_name = fbb.create_string("PixelArtMat");
        let nearest_mat = CookedModelMaterial::create(
            &mut fbb,
            &CookedModelMaterialArgs {
                name: Some(nearest_name),
                texture_filter: TextureFilterMode::Nearest,
                ..Default::default()
            },
        );
        let mats = fbb.create_vector(&[linear_mat, nearest_mat]);
        let model = CookedModel::create(
            &mut fbb,
            &CookedModelArgs {
                format_version: 1,
                materials: Some(mats),
                ..Default::default()
            },
        );
        finish_cooked_model_buffer(&mut fbb, model);
        let buf = fbb.finished_data();

        assert!(cooked_model_buffer_has_identifier(buf));
        let root = root_as_cooked_model(buf).expect("valid CookedModel");
        let parsed_mats = root.materials().unwrap();
        assert_eq!(parsed_mats.len(), 2);
        assert_eq!(parsed_mats.get(0).texture_filter(), TextureFilterMode::Linear);
        assert_eq!(parsed_mats.get(1).texture_filter(), TextureFilterMode::Nearest);
    }

    #[test]
    fn roundtrip_cooked_save_data() {
        let mut fbb = FlatBufferBuilder::new();
        let k = fbb.create_string("high_score");
        let v = IntValue::create(&mut fbb, &IntValueArgs { v: 9999 });
        let entry = PropertyEntry::create(
            &mut fbb,
            &PropertyEntryArgs {
                key: Some(k),
                value_type: VariantValue::IntValue,
                value: Some(v.as_union_value()),
            },
        );
        let entries = fbb.create_vector(&[entry]);
        let save = CookedSaveData::create(
            &mut fbb,
            &CookedSaveDataArgs {
                format_version: 1,
                entries: Some(entries),
                ..Default::default()
            },
        );
        finish_cooked_save_data_buffer(&mut fbb, save);
        let buf = fbb.finished_data();

        assert!(cooked_save_data_buffer_has_identifier(buf));
        let root = root_as_cooked_save_data(buf).expect("valid CookedSaveData");
        let e0 = root.entries().unwrap().get(0);
        assert_eq!(e0.key(), Some("high_score"));
        assert_eq!(e0.value_as_int_value().unwrap().v(), 9999);
    }
}
