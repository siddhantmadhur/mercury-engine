// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Runtime worker discovery, IPC payload conversion, gizmo/pick collectors,
//! SHM/PNG BGRA pixel conversion, and UI Builder overlay conversion.

use std::collections::HashMap;
use std::path::{Path, PathBuf};

use glam::{IVec3, Mat4, Quat, Vec2, Vec3};
use mercury_runtime_ipc::{
    NodeBoundsEntry, RenderMode, SetCameraParams, ShmFrameView, SurfaceKind, TransformDelta,
};
use mercury_scene::map::{EditorScene, MapNode, euler_degrees_to_quat};
use mercury_scene::scene_view::{
    Aabb, AreaLightGizmo, AudioSourceGizmo, BoxColliderGizmo, CameraGizmo, CapsuleColliderGizmo,
    CylinderColliderGizmo, GizmoTargetTransform, LightProbeVolumeGizmo, NodeWorldBounds,
    OVERLAY_RECT, OVERLAY_RECT_FILLED, OVERLAY_TEXT, OverlayBatch, OverlayCmd, PickCandidate,
    PlaneColliderGizmo, PointLightGizmo, SceneGizmoNode, SphereColliderGizmo, ViewState,
};
use mercury_scene::ui_builder::{UiOverlayBatch, UiOverlayCmd};

fn exe_name(stem: &str) -> String {
    #[cfg(target_os = "windows")]
    {
        format!("{stem}.exe")
    }
    #[cfg(not(target_os = "windows"))]
    {
        stem.to_string()
    }
}

/// Locates the `mercury_runtime_host` executable via env override, sibling
/// binary lookup, or repository build directories.
pub fn find_runtime_host_binary() -> Option<PathBuf> {
    if let Ok(path) = std::env::var("MERCURY_RUNTIME_HOST_BIN") {
        let p = PathBuf::from(path);
        if p.is_file() {
            return Some(p);
        }
    }
    find_tool_binary("mercury_runtime_host")
}

/// Locates the `mercury_model_cook` executable via env override, sibling
/// binary lookup, or repository build directories.
pub fn find_model_cook_binary() -> Option<PathBuf> {
    if let Ok(path) = std::env::var("MERCURY_MODEL_COOK_BIN") {
        let p = PathBuf::from(path);
        if p.is_file() {
            return Some(p);
        }
    }
    find_tool_binary("mercury_model_cook")
}

fn find_tool_binary(stem: &str) -> Option<PathBuf> {
    let name = exe_name(stem);
    let mut candidates = Vec::new();

    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            candidates.push(dir.join(&name));
            candidates.push(dir.join("../bin").join(&name));
            candidates.push(dir.join("../../bin").join(&name));
            candidates.push(dir.join("../Resources/bin").join(&name));
        }
        // Walk up from `editor/target/{debug,release}/mercury_editor` to repo root.
        for anc in exe.ancestors().skip(1).take(6) {
            for preset in ["release", "debug", "relwithdebinfo"] {
                candidates.push(anc.join("build").join(preset).join("bin").join(&name));
            }
        }
    }

    if let Ok(cwd) = std::env::current_dir() {
        for anc in cwd.ancestors().take(4) {
            for preset in ["release", "debug", "relwithdebinfo"] {
                candidates.push(anc.join("build").join(preset).join("bin").join(&name));
            }
        }
    }

    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    for anc in manifest_dir.ancestors().take(5) {
        for preset in ["release", "debug", "relwithdebinfo"] {
            candidates.push(anc.join("build").join(preset).join("bin").join(&name));
        }
    }

    candidates.into_iter().find(|p| p.is_file())
}

/// Discovers Mercury public C++ SDK header directories (used by `search_api`).
pub fn find_sdk_include_dirs() -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut roots = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        for anc in exe.ancestors().skip(1).take(6) {
            roots.push(anc.to_path_buf());
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        for anc in cwd.ancestors().take(4) {
            roots.push(anc.to_path_buf());
        }
    }
    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    for anc in manifest_dir.ancestors().take(5) {
        roots.push(anc.to_path_buf());
    }

    for root in roots {
        let mercury_dir = root.join("mercury");
        if mercury_dir.is_dir() && !out.contains(&mercury_dir) {
            out.push(mercury_dir);
        }
        let sdk_inc = root.join("include").join("mercury");
        if sdk_inc.is_dir() && !out.contains(&sdk_inc) {
            out.push(sdk_inc);
        }
    }
    out
}

/// Discovers `examples/` directories for the launcher Example Projects tab.
pub fn find_examples_dirs() -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut roots = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        for anc in exe.ancestors().skip(1).take(6) {
            roots.push(anc.to_path_buf());
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        for anc in cwd.ancestors().take(4) {
            roots.push(anc.to_path_buf());
        }
    }
    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    for anc in manifest_dir.ancestors().take(5) {
        roots.push(anc.to_path_buf());
    }

    for root in roots {
        let examples = root.join("examples");
        if examples.is_dir() && !out.contains(&examples) {
            out.push(examples);
        }
    }
    out
}

/// Discovers `examples-index.json` (used by `search_examples`).
pub fn find_examples_index_path() -> Option<PathBuf> {
    for dir in find_examples_dirs() {
        let idx = dir.join("examples-index.json");
        if idx.is_file() {
            return Some(idx);
        }
        if let Some(parent) = dir.parent() {
            let root_idx = parent.join("examples-index.json");
            if root_idx.is_file() {
                return Some(root_idx);
            }
        }
    }
    None
}

/// Converts a GPUI `ViewState` into a `mercury-runtime-ipc` `SetCameraParams`.
pub fn view_state_to_camera_params(view: &ViewState, surface: SurfaceKind) -> SetCameraParams {
    let view_mat = view.view_matrix().to_cols_array();
    let proj_mat = view.projection_matrix().to_cols_array();
    let cam_pos = view.camera_position();
    SetCameraParams {
        surface: Some(surface),
        view_2d: Some(view.view_2d),
        orthographic: Some(view.view_2d),
        ortho_size: Some(view.ortho_size),
        target: Some([view.target.x, view.target.y, view.target.z]),
        position: Some([cam_pos.x, cam_pos.y, cam_pos.z]),
        distance: Some(view.distance),
        yaw: Some(view.yaw),
        pitch: Some(view.pitch),
        fov: Some(view.fov_y_deg),
        near_clip: Some(view.near),
        far_clip: Some(view.far),
        view_matrix: Some(view_mat),
        proj_matrix: Some(proj_mat),
        render_mode: Some(RenderMode::Lit),
        lighting_enabled: Some(true),
        grid_enabled: Some(false), // GPUI paints the crisp analytical grid directly in overlays
        skybox_enabled: Some(!view.view_2d),
        background: None,
        camera_entity_uid: None,
        render_immediately: Some(false),
    }
}

/// Extracts a fast-path `TransformDelta` for a scene node.
pub fn node_to_transform_delta(node: &MapNode) -> TransformDelta {
    let (pos, rot, scale) = node.transform();
    let quat = euler_degrees_to_quat(rot);
    TransformDelta {
        uid: node.uid,
        position: Some([pos.x, pos.y, pos.z]),
        rotation: Some([rot.x, rot.y, rot.z]),
        rotation_quat: Some([quat.x, quat.y, quat.z, quat.w]),
        scale: Some([scale.x, scale.y, scale.z]),
    }
}

/// Computes a node's local TRS matrix.
pub fn local_matrix_of(node: &MapNode) -> Mat4 {
    let (t, rot, s) = node.transform();
    let r = euler_degrees_to_quat(rot);
    Mat4::from_scale_rotation_translation(s, r, t)
}

/// Computes world transforms `(position, rotation, scale, parent_world_matrix)` for every node UID.
pub fn compute_world_transforms(scene: &EditorScene) -> HashMap<u64, (Vec3, Quat, Vec3, Mat4)> {
    let mut out = HashMap::new();
    fn visit(
        node: &MapNode,
        parent_world: Mat4,
        out: &mut HashMap<u64, (Vec3, Quat, Vec3, Mat4)>,
    ) {
        let local = local_matrix_of(node);
        let world = parent_world * local;
        let (scale, rot, pos) = world.to_scale_rotation_translation();
        out.insert(node.uid, (pos, rot, scale, parent_world));
        for child in &node.children {
            visit(child, world, out);
        }
    }
    visit(scene.map().root(), Mat4::IDENTITY, &mut out);
    out
}

/// Computes the parent world matrix for a specific `target_uid` in O(depth)
/// without allocating a full scene transform map.
fn find_parent_world_matrix(node: &MapNode, target_uid: u64, parent_world: Mat4) -> Option<Mat4> {
    if node.uid == target_uid {
        return Some(parent_world);
    }
    let world = parent_world * local_matrix_of(node);
    for child in &node.children {
        if let Some(found) = find_parent_world_matrix(child, target_uid, world) {
            return Some(found);
        }
    }
    None
}

/// Builds the `GizmoTargetTransform` for the currently selected node, if any.
pub fn selected_gizmo_target(scene: &EditorScene) -> Option<GizmoTargetTransform> {
    let uid = scene.selected_uid();
    if uid == 0 {
        return None;
    }
    let root = scene.map().root();
    if uid == root.uid {
        return None;
    }
    let node = scene.map().find_by_uid(uid)?;
    let parent_world = find_parent_world_matrix(root, uid, Mat4::IDENTITY).unwrap_or(Mat4::IDENTITY);
    let (parent_scale, parent_rot, parent_pos) = parent_world.to_scale_rotation_translation();
    let (pos, rot, scale) = node.transform();
    Some(GizmoTargetTransform::with_parent(
        pos,
        rot,
        scale,
        parent_pos,
        parent_rot,
        parent_scale,
    ))
}

/// Returns `true` if any active node in `scene` references a `ModelRenderer`.
pub fn scene_has_models(scene: &EditorScene) -> bool {
    let mut found = false;
    scene.map().visit(&mut |node: &MapNode| {
        if !found && node.active && node.components.iter().any(|c| c.type_name == "ModelRenderer") {
            found = true;
        }
    });
    found
}

/// Builds `SceneGizmoNode` descriptors for all active nodes in the scene so
/// `SceneView::build_overlays` can draw collider/light/camera/audio/selection gizmos.
pub fn collect_scene_gizmo_nodes(
    scene: &EditorScene,
    cached_bounds: &HashMap<u64, NodeWorldBounds>,
) -> Vec<SceneGizmoNode> {
    let selected_uid = scene.selected_uid();
    let root_uid = scene.map().root().uid;
    let transforms = compute_world_transforms(scene);
    let mut out = Vec::new();

    scene.map().visit(&mut |node: &MapNode| {
        if !node.active && node.uid != selected_uid {
            return;
        }
        let (local_pos, local_rot, local_scale) = node.transform();
        let (world_position, world_rotation, world_scale, _) =
            transforms.get(&node.uid).copied().unwrap_or((
                local_pos,
                euler_degrees_to_quat(local_rot),
                local_scale,
                Mat4::IDENTITY,
            ));

        let mut gizmo = SceneGizmoNode {
            uid: node.uid,
            name: node.name.clone(),
            is_root: node.uid == root_uid,
            selected: node.uid == selected_uid,
            has_mesh: false,
            world_position,
            world_rotation,
            world_scale,
            selection_bounds: cached_bounds.get(&node.uid).copied(),
            ..SceneGizmoNode::default()
        };

        for comp in &node.components {
            match comp.type_name.as_str() {
                "MeshRenderer" | "ModelRenderer" | "SpriteRenderer" | "PrimitiveRenderer" => {
                    gizmo.has_mesh = true;
                }
                "PlaneCollider" => {
                    let normal = comp
                        .properties
                        .get("normal")
                        .and_then(|v| v.as_vec3())
                        .unwrap_or(Vec3::Y);
                    gizmo.plane_collider = Some(PlaneColliderGizmo { normal });
                }
                "BoxCollider" => {
                    let size = comp
                        .properties
                        .get("size")
                        .and_then(|v| v.as_vec3())
                        .unwrap_or(Vec3::ONE);
                    gizmo.box_collider = Some(BoxColliderGizmo { size });
                }
                "SphereCollider" => {
                    let radius = comp.properties.get_float("radius", 0.5) as f32;
                    gizmo.sphere_collider = Some(SphereColliderGizmo { radius });
                }
                "CapsuleCollider" => {
                    let radius = comp.properties.get_float("radius", 0.5) as f32;
                    let height = comp.properties.get_float("height", 2.0) as f32;
                    gizmo.capsule_collider = Some(CapsuleColliderGizmo { radius, height });
                }
                "CylinderCollider" => {
                    let radius = comp.properties.get_float("radius", 0.5) as f32;
                    let height = comp.properties.get_float("height", 2.0) as f32;
                    gizmo.cylinder_collider = Some(CylinderColliderGizmo { radius, height });
                }
                "Camera" => {
                    let fov_deg = comp.properties.get_float("fov", 60.0) as f32;
                    let fit_height = comp.properties.get_float("ortho_size", 5.0) as f32;
                    gizmo.camera = Some(CameraGizmo {
                        fov_deg,
                        fit_height,
                    });
                }
                "DirectionalLight" => {
                    gizmo.directional_light = true;
                }
                "PointLight" => {
                    let range = comp.properties.get_float("range", 10.0) as f32;
                    gizmo.point_light = Some(PointLightGizmo { range });
                }
                "AreaLight" => {
                    let w = comp.properties.get_float("width", 2.0) as f32;
                    let h = comp.properties.get_float("height", 2.0) as f32;
                    let size = comp
                        .properties
                        .get("size")
                        .and_then(|v| v.as_vec2())
                        .unwrap_or(Vec2::new(w, h));
                    gizmo.area_light = Some(AreaLightGizmo { size });
                }
                "LightProbeVolume" => {
                    let size = comp
                        .properties
                        .get("size")
                        .and_then(|v| v.as_vec3())
                        .unwrap_or(Vec3::splat(8.0));
                    let res = comp
                        .properties
                        .get("resolution")
                        .and_then(|v| v.as_vec3())
                        .map(|v| IVec3::new(v.x as i32, v.y as i32, v.z as i32))
                        .unwrap_or(IVec3::splat(4));
                    gizmo.light_probe_volume = Some(LightProbeVolumeGizmo {
                        size,
                        resolution: res,
                    });
                }
                "AudioSource" => {
                    gizmo.audio_source = Some(AudioSourceGizmo {
                        spatial_blend: comp.properties.get_float("spatial_blend", 0.0) as f32,
                        min_distance: comp.properties.get_float("min_distance", 1.0) as f32,
                        max_distance: comp.properties.get_float("max_distance", 20.0) as f32,
                        cone_inner_angle: comp.properties.get_float("cone_inner_angle", 360.0)
                            as f32,
                        cone_outer_angle: comp.properties.get_float("cone_outer_angle", 360.0)
                            as f32,
                    });
                }
                _ => {}
            }
        }

        // Provide fallback unit bounds for mesh nodes if the worker hasn't pushed bounds yet.
        if gizmo.selection_bounds.is_none() && gizmo.has_mesh {
            let model = Mat4::from_scale_rotation_translation(
                world_scale,
                world_rotation,
                world_position,
            );
            gizmo.selection_bounds = Some(NodeWorldBounds::from_model_and_local(
                model,
                Vec3::splat(-0.5),
                Vec3::splat(0.5),
            ));
        }

        out.push(gizmo);
    });

    out
}

/// Builds `PickCandidate`s for local fallback picking when worker picking is unavailable.
pub fn collect_pick_candidates(
    scene: &EditorScene,
    cached_bounds: &HashMap<u64, NodeWorldBounds>,
) -> Vec<PickCandidate> {
    let gizmos = collect_scene_gizmo_nodes(scene, cached_bounds);
    gizmos
        .into_iter()
        .filter(|g| !g.is_root)
        .map(|g| PickCandidate {
            uid: g.uid,
            world_position: g.world_position,
            bounds: g.selection_bounds,
            plane_normal: g.plane_collider.map(|p| g.world_rotation * p.normal),
            camera_fit_height: g.camera.map(|c| c.fit_height),
        })
        .collect()
}

/// Computes the combined world AABB of the entire scene (or `None` if empty).
pub fn scene_world_aabb(
    scene: &EditorScene,
    cached_bounds: &HashMap<u64, NodeWorldBounds>,
) -> Option<Aabb> {
    let gizmos = collect_scene_gizmo_nodes(scene, cached_bounds);
    let mut min = Vec3::splat(f32::INFINITY);
    let mut max = Vec3::splat(f32::NEG_INFINITY);
    let mut any = false;
    for g in gizmos {
        if g.is_root {
            continue;
        }
        any = true;
        if let Some(b) = g.selection_bounds {
            min = min.min(b.world_min);
            max = max.max(b.world_max);
        } else {
            min = min.min(g.world_position - Vec3::splat(0.5));
            max = max.max(g.world_position + Vec3::splat(0.5));
        }
    }
    if any && min.is_finite() && max.is_finite() {
        Some(Aabb::new(min, max))
    } else {
        None
    }
}

/// Converts a worker `NodeBoundsEntry` into a `mercury_scene::scene_view::NodeWorldBounds`.
pub fn ipc_bounds_to_node_world_bounds(
    entry: &NodeBoundsEntry,
    world_matrix: Mat4,
) -> Option<NodeWorldBounds> {
    if !entry.valid {
        return None;
    }
    let (local_min, local_max) = match (entry.local_min, entry.local_max) {
        (Some(lmin), Some(lmax)) => (Vec3::from_array(lmin), Vec3::from_array(lmax)),
        _ => (Vec3::splat(-0.5), Vec3::splat(0.5)),
    };
    Some(NodeWorldBounds {
        model: world_matrix,
        local_min,
        local_max,
        world_min: Vec3::from_array(entry.min),
        world_max: Vec3::from_array(entry.max),
    })
}

/// Copies a BGRA8 SHM frame into a tightly packed `Vec<u8>` suitable for GPUI `RenderImage`.
pub fn copy_shm_bgra(frame: &ShmFrameView<'_>) -> Vec<u8> {
    let row_bytes = (frame.width as usize) * 4;
    let stride = frame.stride as usize;
    let h = frame.height as usize;
    if stride == row_bytes && frame.bytes.len() >= row_bytes * h {
        return frame.bytes[..row_bytes * h].to_vec();
    }
    let mut out = vec![0u8; row_bytes * h];
    for y in 0..h {
        let src_start = y * stride;
        let src_end = src_start + row_bytes;
        if src_end <= frame.bytes.len() {
            let dst_start = y * row_bytes;
            out[dst_start..dst_start + row_bytes]
                .copy_from_slice(&frame.bytes[src_start..src_end]);
        }
    }
    out
}

/// Decodes encoded image bytes (PNG/JPEG/BMP/TGA/WebP) into GPUI-ready BGRA8 pixels,
/// optionally downscaling to fit within `max_w x max_h`.
pub fn decode_image_bytes_to_bgra(
    bytes: &[u8],
    max_w: u32,
    max_h: u32,
) -> Option<(u32, u32, Vec<u8>)> {
    let mut img = image::load_from_memory(bytes).ok()?;
    if max_w > 0 && max_h > 0 && (img.width() > max_w || img.height() > max_h) {
        img = img.thumbnail(max_w, max_h);
    }
    let rgba = img.to_rgba8();
    let (w, h) = rgba.dimensions();
    let mut bgra = rgba.into_raw();
    for px in bgra.chunks_exact_mut(4) {
        px.swap(0, 2);
    }
    Some((w, h, bgra))
}

/// Decodes a local image file on disk into GPUI-ready BGRA8 pixels.
pub fn decode_image_file_to_bgra(
    path: &Path,
    max_w: u32,
    max_h: u32,
) -> Option<(u32, u32, Vec<u8>)> {
    let bytes = std::fs::read(path).ok()?;
    decode_image_bytes_to_bgra(&bytes, max_w, max_h)
}

fn pack_rgba_u8(c: [u8; 4]) -> u32 {
    (c[0] as u32) | ((c[1] as u32) << 8) | ((c[2] as u32) << 16) | ((c[3] as u32) << 24)
}

/// Converts a `UiBuilder` `UiOverlayBatch` into a GPUI-paintable `OverlayBatch`.
pub fn ui_overlay_to_overlay_batch(ui_batch: &UiOverlayBatch) -> OverlayBatch {
    let mut out = OverlayBatch::new();
    for cmd in &ui_batch.commands {
        match cmd {
            UiOverlayCmd::Rect {
                min,
                max,
                color,
                rounding,
                thickness,
            } => {
                out.cmds.push(OverlayCmd {
                    kind: OVERLAY_RECT,
                    rgba: pack_rgba_u8(*color),
                    p: [min[0], min[1], max[0], max[1], 0.0, 0.0, 0.0, 0.0],
                    thickness: *thickness,
                    rounding: *rounding,
                    text_offset: 0,
                    text_len: 0,
                });
            }
            UiOverlayCmd::RectFilled {
                min,
                max,
                color,
                rounding,
            } => {
                out.cmds.push(OverlayCmd {
                    kind: OVERLAY_RECT_FILLED,
                    rgba: pack_rgba_u8(*color),
                    p: [min[0], min[1], max[0], max[1], 0.0, 0.0, 0.0, 0.0],
                    thickness: 0.0,
                    rounding: *rounding,
                    text_offset: 0,
                    text_len: 0,
                });
            }
            UiOverlayCmd::Text { pos, color, text } => {
                let offset = out.text.len() as u32;
                out.text.push_str(text);
                out.cmds.push(OverlayCmd {
                    kind: OVERLAY_TEXT,
                    rgba: pack_rgba_u8(*color),
                    p: [pos[0], pos[1], 0.0, 0.0, 0.0, 0.0, 0.0, 0.0],
                    thickness: 0.0,
                    rounding: 0.0,
                    text_offset: offset,
                    text_len: text.len() as u32,
                });
            }
        }
    }
    out
}
